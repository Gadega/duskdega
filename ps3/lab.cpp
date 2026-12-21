#include "lab.hpp"

#include <cell/cell_fs.h>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <thread>
#include <sys/systime.h>

#include "app_files.hpp"
#include "ps3lab.h"

extern "C" void ps3_log_tee_lab(void);
extern "C" void ps3_gx_stall_report(unsigned seconds);

namespace ps3::lab {
namespace {
bool on = false;
bool firstFrame = true;
std::atomic<unsigned> frames{0};

// No frame for 5 s: say where the renderer's threads are, every 5 s while it lasts. Loads keep the main loop
// running, so a silence this long is a stall.
void watchdog() {
    unsigned last = frames.load(), quiet = 0;
    for (;;) {
        sysUsleep(1000000);
        const unsigned now = frames.load();
        if (now != last || now == 0) {
            last = now;
            quiet = 0;
        } else if (++quiet % 5 == 0) {
            ps3_gx_stall_report(quiet);
        }
    }
}
} // namespace

void init() {
    CellFsStat st{};
    if (cellFsStat("/dev_hdd0/tmp/ps3lab/job.cfg", &st) != 0) {
        return;
    }
    if (ps3lab_init("dusklight") != 0) {
        std::puts("Dusklight PS3: lab link could not start");
        return;
    }
    on = true;
    ps3_log_tee_lab();
    ps3lab_mark("boot");
    std::thread(watchdog).detach();
    std::puts("Dusklight PS3: lab link on (TCP 40404)");
}

bool enabled() {
    return on;
}

void frame() {
    if (!on) {
        return;
    }
    ps3lab_frame();
    frames.fetch_add(1, std::memory_order_relaxed);
    if (firstFrame) {
        firstFrame = false;
        ps3lab_mark("present");
    }
    if (ps3lab_quit_requested()) {
        std::puts("lab: quit requested");
        ps3lab_done(0);
        ps3::app::requestExit();
    }
    char line[128];
    while (ps3lab_poll_cmd(line, sizeof(line))) {
        std::printf("lab: command: %s\n", line);
        if (!ps3::menu::command(line)) {
            std::printf("lab: unknown command: %s\n", line);
        }
    }
    ps3::menu::labFrame();
}

bool pad(int port, uint16_t& digital1, uint16_t& digital2, uint8_t sticks[4], bool& hasSticks) {
    if (!on) {
        return false;
    }
    const uint32_t buttons = ps3lab_pad_buttons(port);
    hasSticks = ps3lab_pad_sticks(port, sticks) != 0;
    // PS3LAB_BTN_*: the low byte is the pad's first digital byte, the high byte its second.
    digital1 = buttons & 0xFF;
    digital2 = (buttons >> 8) & 0xFF;
    return buttons != 0 || hasSticks;
}

} // namespace ps3::lab
