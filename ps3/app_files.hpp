#pragma once

#include <string>

// Where the installed package lives and what it holds.
//
// Installed as a .pkg, the console runs /dev_hdd0/game/DUSK00001/USRDIR/EBOOT.BIN. The user copies
// their disc image (any name, .rvz/.iso/.gcm) into that game folder or its USRDIR, and the log is
// written next to it. Booted as a bare ELF/SELF (RPCS3 "Boot file"), the game folder is /app_home.
namespace ps3::app {

inline constexpr char TitleId[] = "DUSK00001";

// Resolves the game folder from argv[0] and starts mirroring stdout/stderr into <folder>/log.txt
// and /dev_usb000/dusklight_log.txt.
void init(const char* argv0);

// The folder the package was installed to, e.g. "/dev_hdd0/game/DUSK00001".
const std::string& gameDirectory();

// The first disc image found in the game folder, its USRDIR, or /app_home. Empty when none exists.
std::string findDiscImage();

// Shows a system error dialog over a black screen until the user dismisses it.
// Must run before the game's RSX backend is initialized.
void showFatalError(const char* message);

// Services XMB events (Quit Game from the PS button menu). Call once per frame.
void poll();

// Leaves for the XMB at the next poll, the same way as the XMB's Quit Game.
void requestExit();

} // namespace ps3::app
