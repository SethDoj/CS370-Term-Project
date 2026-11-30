#include "csvlog.h"

#include "crc.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Write all of buf, retrying on EINTR and short writes. Returns 0 or -1.
static int write_all(int fd, const char *buf, size_t len)
{
    // Invariant: buf[0..len) is what remains to be written.
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            log_msg(LVL_ERROR, "event=csv_write_failed err=%s", strerror(errno));
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int sync_fd(int fd)
{
    if (fdatasync(fd) != 0) {
        log_msg(LVL_ERROR, "event=csv_sync_failed err=%s", strerror(errno));
        return -1;
    }
    return 0;
}

// Read exactly len bytes at off. Returns 0, or -1 (logged).
static int pread_all(int fd, char *buf, size_t len, off_t off)
{
    // Invariant: buf[0..done) holds the bytes at off..off+done.
    for (size_t done = 0; done < len;) {
        ssize_t n = pread(fd, buf + done, len - done, off + (off_t)done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            log_msg(LVL_ERROR, "event=csv_read_failed err=%s", n < 0 ? strerror(errno) : "eof");
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

// Offset of the last '\n' in bytes [0, end), -1 if there is none, -2 on error.
static off_t last_nl_before(int fd, off_t end)
{
    char buf[CSV_ROW_MAX];

    // Invariant: bytes [end, original end) contain no '\n'.
    while (end > 0) {
        size_t len = (end < (off_t)sizeof buf) ? (size_t)end : sizeof buf;
        off_t off = end - (off_t)len;
        if (pread_all(fd, buf, len, off) != 0)
            return -2;
        for (size_t i = len; i > 0; i--)
            if (buf[i - 1] == '\n')
                return off + (off_t)(i - 1);
        end = off;
    }
    return -1;
}

// Cut the file back to its last good line: a row with a valid CRC, or the
// header. A crash can only tear the final row (one write() per row), so only
// the tail is examined; bad rows earlier in the file are left for readers to
// skip. Copies the last good data row (no '\n') to last, or "" if there is
// none. Returns the new size, or -1 on error.
static off_t repair_tail(int fd, off_t size, char *last, size_t cap)
{
    char row[CSV_ROW_MAX];

    // Invariant: everything in [size, original size) is torn or fails its CRC.
    while (size > 0) {
        char c;
        if (pread_all(fd, &c, 1, size - 1) != 0)
            return -1;
        int whole = (c == '\n');
        off_t nl = last_nl_before(fd, whole ? size - 1 : size);
        if (nl == -2)
            return -1;
        off_t start = nl + 1;
        if (whole && start == 0)
            break; // the header line
        size_t len = (size_t)(size - start);
        if (whole && len <= sizeof row) {
            if (pread_all(fd, row, len, start) != 0)
                return -1;
            if (csvlog_row_ok(row, len)) {
                if (last != NULL && cap > 0)
                    snprintf(last, cap, "%.*s", (int)(len - 1), row);
                break;
            }
        }
        size = start;
    }
    return size;
}

int csvlog_open(const char *path, const char *header, char *last, size_t cap)
{
    struct stat st;
    off_t size;
    // O_RDWR so the tail can be read back and truncated.
    int fd = open(path, O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC, 0644);

    if (last != NULL && cap > 0)
        last[0] = '\0';
    if (fd < 0) {
        log_msg(LVL_ERROR, "event=csv_open_failed path=%s err=%s", path, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0) {
        log_msg(LVL_ERROR, "event=csv_stat_failed path=%s err=%s", path, strerror(errno));
        goto fail;
    }

    size = repair_tail(fd, st.st_size, last, cap);
    if (size < 0)
        goto fail;
    if (size != st.st_size) {
        log_msg(LVL_WARN, "event=csv_truncated path=%s bytes=%lld", path,
                (long long)(st.st_size - size));
        if (ftruncate(fd, size) != 0) {
            log_msg(LVL_ERROR, "event=csv_truncate_failed path=%s err=%s", path,
                    strerror(errno));
            goto fail;
        }
        if (size > 0 && sync_fd(fd) != 0)
            goto fail;
    }

    // New file, or one whose header itself was torn.
    if (size == 0) {
        if (write_all(fd, header, strlen(header)) != 0 || write_all(fd, "\n", 1) != 0 ||
            sync_fd(fd) != 0)
            goto fail;
    }
    return fd;

fail:
    close(fd);
    return -1;
}

int csvlog_append(int fd, const char *fields)
{
    char row[CSV_ROW_MAX];
    size_t len = strlen(fields);

    // ",XXXXXXXX\n" is 10 bytes.
    if (len + 10 > sizeof row) {
        log_msg(LVL_ERROR, "event=csv_row_too_long len=%zu", len);
        return -1;
    }
    memcpy(row, fields, len);
    snprintf(row + len, sizeof row - len, ",%08X\n", (unsigned)crc32(fields, len));

    // One write() per row: a crash leaves at most one torn row, at the end.
    if (write_all(fd, row, len + 10) != 0)
        return -1;
    return sync_fd(fd);
}

int csvlog_row_ok(const char *row, size_t len)
{
    uint32_t want = 0;

    if (len > 0 && row[len - 1] == '\n')
        len--;
    // Need at least one field byte, a comma and 8 uppercase hex digits.
    if (len < 10 || row[len - 9] != ',')
        return 0;
    for (size_t i = len - 8; i < len; i++) {
        char c = row[i];
        if (c >= '0' && c <= '9')
            want = (want << 4) | (uint32_t)(c - '0');
        else if (c >= 'A' && c <= 'F')
            want = (want << 4) | (uint32_t)(c - 'A' + 10);
        else
            return 0;
    }
    return want == crc32(row, len - 9);
}
