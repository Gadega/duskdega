/*
 * ps3lab.h — in-game telemetry + command channel for PS3 Lab (PSL1GHT).
 *
 * Single header. In exactly ONE .c/.cpp file:
 *     #define PS3LAB_IMPLEMENTATION
 *     #include "ps3lab.h"
 *
 * What it does
 *   - Starts one low-priority PPU thread that LISTENS on TCP port 40404
 *     (the PC connects out to the PS3: works with WSL2 NAT, no firewall rules).
 *   - Everything you log goes into a static ring buffer (no malloc) and is
 *     streamed to the PC as soon as it connects. Lines logged before the PC
 *     connects are kept (oldest dropped if the ring fills; the drop count is
 *     reported). If the console hard-hangs, the PC already has every line that
 *     was sent before the hang.
 *   - A heartbeat line every second with frame count and FPS, so the PC can
 *     tell "running", "slow", "PPU alive but no frames (RSX stuck)" and "dead".
 *   - Commands from the PC (scripted pad input, quit, custom) are queued for
 *     the game to read, so tests do not depend on webMAN's virtual pad.
 *
 * Minimal integration
 *     ps3lab_init("fluxer");          // early in main(), after netInitialize is OK to call twice
 *     ps3lab_log("loaded %s", map);   // anywhere, any thread
 *     ps3lab_mark("ingame");          // named milestones the test plan waits for
 *     ps3lab_frame();                 // once per presented frame (after flip)
 *     ps3lab_pad_apply(0, &pad);      // after ioPadGetData(0, &pad): merges scripted input
 *     if (ps3lab_quit_requested()) ...// PC asked the app to exit cleanly
 *
 * Wire protocol (PS3 -> PC), one line each, '\n' terminated:
 *     HELLO ps3lab/1 project=<p> job=<id> uptime_ms=<t> dropped=<n>
 *     L <ms> <text>                          log line
 *     M <ms> <name>                          milestone
 *     H <ms> frame=<n> fps=<x.y> dropped=<n> heartbeat (1 Hz, from the lab thread)
 *     D <ms> <code>                          ps3lab_done()
 * PC -> PS3, one line each:
 *     PAD <port> <buttons-hex> <ms>          hold buttons (PS3LAB_BTN_* bitmask) for ms
 *     STICK <port> <lx> <ly> <rx> <ry> <ms>  hold sticks (0..255, 128 = centre) for ms
 *     QUIT                                   sets ps3lab_quit_requested()
 *     anything else                          queued for ps3lab_poll_cmd()
 *
 * Job config: the PC writes /dev_hdd0/tmp/ps3lab/job.cfg before launch
 * (lines "job=<id>", "port=<n>"). Missing file = defaults; still works for
 * manual runs.
 */
#ifndef PS3LAB_H
#define PS3LAB_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef PS3LAB_PORT
#define PS3LAB_PORT 40404
#endif
#ifndef PS3LAB_RING_SIZE
#define PS3LAB_RING_SIZE (128 * 1024)
#endif
#ifndef PS3LAB_LINE_MAX
#define PS3LAB_LINE_MAX 512
#endif

/* Button bits for PAD commands (same bit order as the DS3 digital report). */
enum {
    PS3LAB_BTN_SELECT = 1u << 0,  PS3LAB_BTN_L3 = 1u << 1,  PS3LAB_BTN_R3 = 1u << 2,
    PS3LAB_BTN_START = 1u << 3,   PS3LAB_BTN_UP = 1u << 4,  PS3LAB_BTN_RIGHT = 1u << 5,
    PS3LAB_BTN_DOWN = 1u << 6,    PS3LAB_BTN_LEFT = 1u << 7,
    PS3LAB_BTN_L2 = 1u << 8,      PS3LAB_BTN_R2 = 1u << 9,  PS3LAB_BTN_L1 = 1u << 10,
    PS3LAB_BTN_R1 = 1u << 11,     PS3LAB_BTN_TRIANGLE = 1u << 12, PS3LAB_BTN_CIRCLE = 1u << 13,
    PS3LAB_BTN_CROSS = 1u << 14,  PS3LAB_BTN_SQUARE = 1u << 15
};

int  ps3lab_init(const char *project);              /* 0 on success; safe to call once */
void ps3lab_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ps3lab_write(const char *text);                /* raw line, no formatting (async-signal-ish safe) */
void ps3lab_mark(const char *milestone);
void ps3lab_frame(void);
void ps3lab_done(int code);                         /* final line; flushes for up to 1 s */
int  ps3lab_connected(void);
int  ps3lab_quit_requested(void);
int  ps3lab_poll_cmd(char *out, size_t out_size);   /* 1 if a command was copied */
/* Scripted input. Merge into a PSL1GHT padData after ioPadGetData. The struct
 * is passed as void* so this header does not depend on <io/pad.h>. */
void ps3lab_pad_apply(int port, void *pad_data);
/* Raw access for engines with their own input layer. */
uint32_t ps3lab_pad_buttons(int port);              /* PS3LAB_BTN_* currently held by script */
int  ps3lab_pad_sticks(int port, uint8_t out[4]);   /* 1 if script overrides sticks */

#ifdef __cplusplus
}
#endif

/* ======================================================================== */
#ifdef PS3LAB_IMPLEMENTATION

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <net/net.h>
#include <net/socket.h>
#include <netinet/in.h>
#include <sys/thread.h>
#include <sys/mutex.h>
#include <sys/systime.h>
#include <sys/file.h>
#include <sysmodule/sysmodule.h>
#include <io/pad.h>

#define PS3LAB_CMDQ 16
#define PS3LAB_PORTS 4

typedef struct {
    uint32_t buttons; uint64_t buttons_until;
    uint8_t sticks[4]; uint64_t sticks_until;
} ps3lab_script_pad;

static struct {
    int inited;
    sys_mutex_t mtx;
    sys_ppu_thread_t thread;
    char project[32];
    char job[64];
    int port;
    /* ring buffer of bytes; head = write position, tail = next byte to send */
    char ring[PS3LAB_RING_SIZE];
    size_t head, tail;
    uint64_t dropped;
    volatile int connected;
    volatile int quit;
    /* frames */
    volatile uint64_t frames;
    /* commands */
    char cmdq[PS3LAB_CMDQ][128];
    int cmd_r, cmd_w;
    ps3lab_script_pad pads[PS3LAB_PORTS];
    uint64_t t0;
} g_ps3lab;

static uint64_t ps3lab__now_us(void) { return sysGetSystemTime(); }
static uint64_t ps3lab__ms(void) { return (ps3lab__now_us() - g_ps3lab.t0) / 1000u; }

static void ps3lab__lock(void)   { sysMutexLock(g_ps3lab.mtx, 0); }
static void ps3lab__unlock(void) { sysMutexUnlock(g_ps3lab.mtx); }

static void ps3lab__close(int fd) {
    if (fd < 0) return;
#ifdef SOCKET_FD_MASK
    netClose(fd & ~SOCKET_FD_MASK);
#else
    netClose(fd);
#endif
}

/* Append bytes to the ring, dropping whole oldest bytes if full. Caller holds lock. */
static void ps3lab__push(const char *s, size_t n) {
    const size_t cap = PS3LAB_RING_SIZE;
    if (n >= cap) { s += n - (cap - 1); n = cap - 1; }
    size_t used = g_ps3lab.head - g_ps3lab.tail;
    if (used + n > cap - 1) {
        size_t drop = used + n - (cap - 1);
        /* drop to the next line boundary so the PC never sees half a line */
        size_t t = g_ps3lab.tail + drop;
        while (t < g_ps3lab.head && g_ps3lab.ring[t % cap] != '\n') t++;
        if (t < g_ps3lab.head) t++;
        g_ps3lab.dropped += t - g_ps3lab.tail;
        g_ps3lab.tail = t;
    }
    for (size_t i = 0; i < n; i++) g_ps3lab.ring[(g_ps3lab.head + i) % cap] = s[i];
    g_ps3lab.head += n;
}

static void ps3lab__line(char type, const char *text) {
    if (!g_ps3lab.inited) return;
    char buf[PS3LAB_LINE_MAX];
    int n = snprintf(buf, sizeof buf, "%c %llu ", type, (unsigned long long)ps3lab__ms());
    if (n < 0) return;
    size_t k = (size_t)n;
    for (const char *p = text; *p && k < sizeof buf - 1; p++)
        buf[k++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
    buf[k++] = '\n';
    ps3lab__lock();
    ps3lab__push(buf, k);
    ps3lab__unlock();
}

static void ps3lab__read_cfg(void) {
    s32 fd; u64 got = 0; char buf[512];
    if (sysLv2FsOpen("/dev_hdd0/tmp/ps3lab/job.cfg", SYS_O_RDONLY, &fd, 0, NULL, 0) != 0) return;
    if (sysLv2FsRead(fd, buf, sizeof buf - 1, &got) != 0) got = 0;
    sysLv2FsClose(fd);
    buf[got] = 0;
    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (!strncmp(line, "job=", 4)) {
            strncpy(g_ps3lab.job, line + 4, sizeof g_ps3lab.job - 1);
        } else if (!strncmp(line, "port=", 5)) {
            int p = 0; for (char *c = line + 5; *c >= '0' && *c <= '9'; c++) p = p * 10 + (*c - '0');
            if (p > 0 && p < 65536) g_ps3lab.port = p;
        }
        line = nl ? nl + 1 : NULL;
    }
    char *cr = strchr(g_ps3lab.job, '\r'); if (cr) *cr = 0;
}

static unsigned long ps3lab__hex(const char **p) {
    unsigned long v = 0; const char *s = *p;
    while (*s == ' ') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    for (;; s++) {
        int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10
              : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
        if (d < 0) break;
        v = v * 16 + (unsigned)d;
    }
    *p = s; return v;
}
static unsigned long ps3lab__dec(const char **p) {
    unsigned long v = 0; const char *s = *p;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (unsigned)(*s++ - '0');
    *p = s; return v;
}

/* Handle one command line from the PC. */
static void ps3lab__command(const char *c) {
    uint64_t now = ps3lab__now_us();
    if (!strncmp(c, "PAD ", 4)) {
        const char *p = c + 4;
        unsigned long port = ps3lab__dec(&p), btn = ps3lab__hex(&p), ms = ps3lab__dec(&p);
        if (port < PS3LAB_PORTS) {
            ps3lab__lock();
            g_ps3lab.pads[port].buttons = (uint32_t)btn;
            g_ps3lab.pads[port].buttons_until = now + (uint64_t)ms * 1000u;
            ps3lab__unlock();
        }
        ps3lab__line('L', c);
        return;
    }
    if (!strncmp(c, "STICK ", 6)) {
        const char *p = c + 6;
        unsigned long port = ps3lab__dec(&p);
        unsigned long a = ps3lab__dec(&p), b = ps3lab__dec(&p), d = ps3lab__dec(&p), e = ps3lab__dec(&p);
        unsigned long ms = ps3lab__dec(&p);
        if (port < PS3LAB_PORTS) {
            ps3lab__lock();
            g_ps3lab.pads[port].sticks[0] = (uint8_t)a; g_ps3lab.pads[port].sticks[1] = (uint8_t)b;
            g_ps3lab.pads[port].sticks[2] = (uint8_t)d; g_ps3lab.pads[port].sticks[3] = (uint8_t)e;
            g_ps3lab.pads[port].sticks_until = now + (uint64_t)ms * 1000u;
            ps3lab__unlock();
        }
        ps3lab__line('L', c);
        return;
    }
    if (!strcmp(c, "QUIT")) { g_ps3lab.quit = 1; ps3lab__line('L', "QUIT requested by PC"); return; }
    ps3lab__lock();
    int next = (g_ps3lab.cmd_w + 1) % PS3LAB_CMDQ;
    if (next != g_ps3lab.cmd_r) {
        strncpy(g_ps3lab.cmdq[g_ps3lab.cmd_w], c, sizeof g_ps3lab.cmdq[0] - 1);
        g_ps3lab.cmdq[g_ps3lab.cmd_w][sizeof g_ps3lab.cmdq[0] - 1] = 0;
        g_ps3lab.cmd_w = next;
    }
    ps3lab__unlock();
}

static int ps3lab__send_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t s = send(fd, p, n, 0);
        if (s <= 0) return -1;
        p += s; n -= (size_t)s;
    }
    return 0;
}

static void ps3lab__thread(void *arg) {
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { sysThreadExit(0); return; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)g_ps3lab.port); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 1) != 0) {
        ps3lab__close(ls); sysThreadExit(0); return;
    }
    uint64_t last_hb = 0, last_frames = 0;
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) { sysUsleep(100000); continue; }
        struct timeval tv = { 0, 50000 };  /* recv poll interval: 50 ms */
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        struct timeval stv = { 2, 0 };
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof stv);
        char hello[256];
        ps3lab__lock();
        int hn = snprintf(hello, sizeof hello, "HELLO ps3lab/1 project=%s job=%s uptime_ms=%llu dropped=%llu\n",
                          g_ps3lab.project, g_ps3lab.job[0] ? g_ps3lab.job : "-",
                          (unsigned long long)ps3lab__ms(), (unsigned long long)g_ps3lab.dropped);
        ps3lab__unlock();
        if (hn < 0 || ps3lab__send_all(c, hello, (size_t)hn) != 0) { ps3lab__close(c); continue; }
        g_ps3lab.connected = 1;
        char inbuf[256]; size_t inlen = 0;
        for (;;) {
            /* heartbeat */
            uint64_t now = ps3lab__now_us();
            if (now - last_hb >= 1000000u) {
                uint64_t f = g_ps3lab.frames;
                double fps = last_hb ? (double)(f - last_frames) * 1e6 / (double)(now - last_hb) : 0.0;
                char hb[128];
                snprintf(hb, sizeof hb, "frame=%llu fps=%.1f dropped=%llu",
                         (unsigned long long)f, fps, (unsigned long long)g_ps3lab.dropped);
                ps3lab__line('H', hb);
                last_hb = now; last_frames = f;
            }
            /* drain ring */
            char chunk[4096]; size_t n = 0, start;
            ps3lab__lock();
            start = g_ps3lab.tail;
            while (n < sizeof chunk && start + n < g_ps3lab.head) {
                chunk[n] = g_ps3lab.ring[(start + n) % PS3LAB_RING_SIZE]; n++;
            }
            ps3lab__unlock();
            if (n) {
                if (ps3lab__send_all(c, chunk, n) != 0) break;
                /* the ring may have dropped past `start` meanwhile: only move forward */
                ps3lab__lock();
                if (g_ps3lab.tail < start + n) g_ps3lab.tail = start + n;
                ps3lab__unlock();
            }
            /* read commands (blocks up to SO_RCVTIMEO) */
            ssize_t r = recv(c, inbuf + inlen, sizeof inbuf - 1 - inlen, 0);
            if (r == 0) break;                    /* PC closed */
            if (r > 0) {
                inlen += (size_t)r;
                for (;;) {
                    char *nl = (char *)memchr(inbuf, '\n', inlen);
                    if (!nl) { if (inlen >= sizeof inbuf - 1) inlen = 0; break; }
                    *nl = 0;
                    if (nl > inbuf && nl[-1] == '\r') nl[-1] = 0;
                    ps3lab__command(inbuf);
                    size_t used = (size_t)(nl - inbuf) + 1;
                    memmove(inbuf, nl + 1, inlen - used); inlen -= used;
                }
            }
        }
        g_ps3lab.connected = 0;
        ps3lab__close(c);
    }
}

int ps3lab_init(const char *project) {
    if (g_ps3lab.inited) return 0;
    memset(&g_ps3lab, 0, sizeof g_ps3lab);
    g_ps3lab.t0 = ps3lab__now_us();
    g_ps3lab.port = PS3LAB_PORT;
    strncpy(g_ps3lab.project, project ? project : "app", sizeof g_ps3lab.project - 1);
    for (int i = 0; i < PS3LAB_PORTS; i++) g_ps3lab.pads[i].sticks[0] = g_ps3lab.pads[i].sticks[1] =
        g_ps3lab.pads[i].sticks[2] = g_ps3lab.pads[i].sticks[3] = 128;
    ps3lab__read_cfg();
    sys_mutex_attr_t attr; memset(&attr, 0, sizeof attr);
    attr.attr_protocol = SYS_MUTEX_PROTOCOL_FIFO;
    attr.attr_recursive = SYS_MUTEX_ATTR_NOT_RECURSIVE;
    attr.attr_pshared = SYS_MUTEX_ATTR_NOT_PSHARED;
    attr.attr_adaptive = SYS_MUTEX_ATTR_NOT_ADAPTIVE;
    strncpy(attr.name, "ps3lab", sizeof attr.name - 1);
    if (sysMutexCreate(&g_ps3lab.mtx, &attr) != 0) return -1;
    sysModuleLoad(SYSMODULE_NET);
    netInitialize();                      /* returns an error if already initialised: fine */
    g_ps3lab.inited = 1;
    /* priority 3000 = below typical game threads (lower number = higher priority) */
    if (sysThreadCreate(&g_ps3lab.thread, ps3lab__thread, NULL, 3000, 64 * 1024, 0, (char *)"ps3lab") != 0) {
        g_ps3lab.inited = 0; return -2;
    }
    ps3lab_log("ps3lab up project=%s job=%s port=%d", g_ps3lab.project,
               g_ps3lab.job[0] ? g_ps3lab.job : "-", g_ps3lab.port);
    return 0;
}

void ps3lab_log(const char *fmt, ...) {
    char buf[PS3LAB_LINE_MAX - 32];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    ps3lab__line('L', buf);
}
void ps3lab_write(const char *text) { ps3lab__line('L', text); }
void ps3lab_mark(const char *m) { ps3lab__line('M', m); }
void ps3lab_frame(void) { g_ps3lab.frames++; }
int  ps3lab_connected(void) { return g_ps3lab.connected; }
int  ps3lab_quit_requested(void) { return g_ps3lab.quit; }

void ps3lab_done(int code) {
    char b[24]; snprintf(b, sizeof b, "%d", code);
    ps3lab__line('D', b);
    for (int i = 0; i < 20 && g_ps3lab.connected; i++) {   /* up to 1 s to flush */
        ps3lab__lock(); int empty = g_ps3lab.tail == g_ps3lab.head; ps3lab__unlock();
        if (empty) break;
        sysUsleep(50000);
    }
}

int ps3lab_poll_cmd(char *out, size_t out_size) {
    int got = 0;
    ps3lab__lock();
    if (g_ps3lab.cmd_r != g_ps3lab.cmd_w) {
        strncpy(out, g_ps3lab.cmdq[g_ps3lab.cmd_r], out_size - 1); out[out_size - 1] = 0;
        g_ps3lab.cmd_r = (g_ps3lab.cmd_r + 1) % PS3LAB_CMDQ; got = 1;
    }
    ps3lab__unlock();
    return got;
}

uint32_t ps3lab_pad_buttons(int port) {
    if (port < 0 || port >= PS3LAB_PORTS) return 0;
    return ps3lab__now_us() < g_ps3lab.pads[port].buttons_until ? g_ps3lab.pads[port].buttons : 0;
}
int ps3lab_pad_sticks(int port, uint8_t out[4]) {
    if (port < 0 || port >= PS3LAB_PORTS) return 0;
    if (ps3lab__now_us() >= g_ps3lab.pads[port].sticks_until) return 0;
    memcpy(out, g_ps3lab.pads[port].sticks, 4); return 1;
}

void ps3lab_pad_apply(int port, void *pad_data) {
    padData *pd = (padData *)pad_data;
    uint32_t b = ps3lab_pad_buttons(port);
    uint8_t st[4];
    int sticks = ps3lab_pad_sticks(port, st);
    if (!b && !sticks) return;
    if (pd->len < 8) pd->len = 8;          /* make sure the game treats it as fresh data */
    if (b & PS3LAB_BTN_SELECT) pd->BTN_SELECT = 1;
    if (b & PS3LAB_BTN_L3) pd->BTN_L3 = 1;
    if (b & PS3LAB_BTN_R3) pd->BTN_R3 = 1;
    if (b & PS3LAB_BTN_START) pd->BTN_START = 1;
    if (b & PS3LAB_BTN_UP) pd->BTN_UP = 1;
    if (b & PS3LAB_BTN_RIGHT) pd->BTN_RIGHT = 1;
    if (b & PS3LAB_BTN_DOWN) pd->BTN_DOWN = 1;
    if (b & PS3LAB_BTN_LEFT) pd->BTN_LEFT = 1;
    if (b & PS3LAB_BTN_L2) pd->BTN_L2 = 1;
    if (b & PS3LAB_BTN_R2) pd->BTN_R2 = 1;
    if (b & PS3LAB_BTN_L1) pd->BTN_L1 = 1;
    if (b & PS3LAB_BTN_R1) pd->BTN_R1 = 1;
    if (b & PS3LAB_BTN_TRIANGLE) pd->BTN_TRIANGLE = 1;
    if (b & PS3LAB_BTN_CIRCLE) pd->BTN_CIRCLE = 1;
    if (b & PS3LAB_BTN_CROSS) pd->BTN_CROSS = 1;
    if (b & PS3LAB_BTN_SQUARE) pd->BTN_SQUARE = 1;
    if (sticks) {
        pd->ANA_L_H = st[0]; pd->ANA_L_V = st[1]; pd->ANA_R_H = st[2]; pd->ANA_R_V = st[3];
    }
}

#endif /* PS3LAB_IMPLEMENTATION */
#endif /* PS3LAB_H */
