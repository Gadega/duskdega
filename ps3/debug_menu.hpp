#pragma once

#include <dolphin/pad.h>

// The PS3 debug menu (SELECT): frame rate, internal resolution, FPS counter, warp, screenshots, exit to the XMB.
// L3 takes a screenshot at any time. Everything runs on the game's main thread except the PNG writer.
namespace ps3::menu {

// A short message on the screen (lab recordings).
void notify(const char* text);

// Port 0's pad, once per PADRead: runs the menu and the L3 screenshot key. Clears status while the menu
// has the pad, so the game does not see menu presses.
void onPad(u16 digital1, u16 digital2, PADStatus& status);

// True while the menu has the pad (open, or closing until every button is up): the game gets no input.
bool wantsPad();

// Once per frame from the main loop's retrace: the FPS counter and on-screen messages.
void frame();

} // namespace ps3::menu

extern "C" {
// 0: 30 fps, 1: 60 fps, 2: uncapped, 3: 10 fps; every mode but 0 interpolates between 30 Hz game ticks.
int ps3_frame_mode(void);
// Vblanks per frame for ps3_vi_pace: 2, 1 or 0.
unsigned ps3_frame_interval(void);
// The menu's settings as one line, for the perf heartbeat.
const char* ps3_menu_settings(void);
}
