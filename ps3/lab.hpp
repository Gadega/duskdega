#pragma once

#include <cstdint>

// The PS3 Lab link: on only when the lab left its job file on the console (/dev_hdd0/tmp/ps3lab/job.cfg), so a
// normal install never opens a socket. Carries every log line, the frame count, milestones, scripted pad input and
// text commands (debug menu settings, warps, the game's console commands).
namespace ps3::lab {

// Starts the link when the job file is there. Call once, early.
void init();
bool enabled();
// Once per shown frame, main thread: counts the frame, runs queued commands, reports scene changes.
void frame();
// Scripted pad state for a port. False when the script holds nothing. digital1/2 are the DualShock 3 bytes, sticks
// are lx, ly, rx, ry (0..255); hasSticks says whether the script holds the sticks.
bool pad(int port, uint16_t& digital1, uint16_t& digital2, uint8_t sticks[4], bool& hasSticks);

} // namespace ps3::lab

namespace ps3::menu {
// One text command (see the list in debug_menu.cpp). Main thread. Returns false when the command is unknown.
bool command(const char* line);
// A warp was asked through `warp ... tag`: reports "lab: warp done <tag>" once the scene has settled.
void labFrame();
} // namespace ps3::menu
