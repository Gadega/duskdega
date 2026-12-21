// Mirrors stdout/stderr into log files while still passing them to the TTY.
// C because <sys/syscalls.h> uses `new` as a parameter name.
#include <string.h>
#include <cell/cell_fs.h>
#include <sys/syscalls.h>

#define MAX_LOGS 2

static int log_fds[MAX_LOGS] = {-1, -1};
static _ssize_t (*original_write)(struct _reent*, int, const void*, size_t);

// The PS3 Lab link (lab.c) takes whole lines: stdout and stderr each collect theirs (stdio locks each stream).
void ps3lab_write(const char* text);
static volatile int lab_lines;
static char lab_line[2][1360];
static unsigned lab_len[2];

static void lab_feed(int which, const char* data, size_t size)
{
    char* line = lab_line[which];
    unsigned n = lab_len[which];
    for (size_t i = 0; i < size; i++) {
        if (data[i] == '\n' || n == sizeof(lab_line[0]) - 1) {
            line[n] = 0;
            // The engine's debug lines (thousands at each load) stay in log.txt: the lab's runner loses its place in
            // a run of over 20000 lines.
            if (n != 0 && strncmp(line, "[DEBUG", 6) != 0) {
                ps3lab_write(line);
            }
            n = 0;
            if (data[i] == '\n') {
                continue;
            }
        }
        line[n++] = data[i];
    }
    lab_len[which] = n;
}

static _ssize_t tee_write(struct _reent* reent, int fd, const void* data, size_t size)
{
    _ssize_t result = original_write ? original_write(reent, fd, data, size) : (_ssize_t)size;
    if ((fd == 1 || fd == 2) && size != 0) {
        if (lab_lines) {
            lab_feed(fd - 1, data, size);
        }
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

static void hook(void)
{
    if (__syscalls.write_r != tee_write) {
        original_write = __syscalls.write_r;
        __syscalls.write_r = tee_write;
    }
}

// Every line printed from now on also goes to the PS3 Lab link.
void ps3_log_tee_lab(void)
{
    hook();
    lab_lines = 1;
}

// Adds an open file to the logs; returns 0 when all slots are taken.
int ps3_log_tee_add(int fd)
{
    for (int i = 0; i < MAX_LOGS; i++) {
        if (log_fds[i] < 0) {
            log_fds[i] = fd;
            hook();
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
