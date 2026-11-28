// Mirrors stdout/stderr into log files while still passing them to the TTY.
// C because <sys/syscalls.h> uses `new` as a parameter name.
#include <cell/cell_fs.h>
#include <sys/syscalls.h>

#define MAX_LOGS 2

static int log_fds[MAX_LOGS] = {-1, -1};
static _ssize_t (*original_write)(struct _reent*, int, const void*, size_t);

static _ssize_t tee_write(struct _reent* reent, int fd, const void* data, size_t size)
{
    _ssize_t result = original_write ? original_write(reent, fd, data, size) : (_ssize_t)size;
    if ((fd == 1 || fd == 2) && size != 0) {
        for (int i = 0; i < MAX_LOGS; i++) {
            int log = log_fds[i];
            if (log >= 0) {
                uint64_t written = 0;
                cellFsWrite(log, data, size, &written);
            }
        }
    }
    return result;
}

// Adds an open file to the logs; returns 0 when all slots are taken.
int ps3_log_tee_add(int fd)
{
    for (int i = 0; i < MAX_LOGS; i++) {
        if (log_fds[i] < 0) {
            log_fds[i] = fd;
            if (__syscalls.write_r != tee_write) {
                original_write = __syscalls.write_r;
                __syscalls.write_r = tee_write;
            }
            return 1;
        }
    }
    return 0;
}

void ps3_log_tee_close(void)
{
    for (int i = 0; i < MAX_LOGS; i++) {
        int fd = log_fds[i];
        log_fds[i] = -1;
        if (fd >= 0) {
            cellFsClose(fd);
        }
    }
}
