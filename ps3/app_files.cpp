#include "app_files.hpp"

#include <cell/cell_fs.h>
#include <cell/msg_dialog.h>
#include <cell/sysutil.h>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <lv2/process.h>
#include <strings.h>
#include <sys/systime.h>
#include <thread>

#include "rsx_display.hpp"

extern "C" {
int ps3_log_tee_add(int fd);
void ps3_log_tee_close(void);
void ps3_audio_shutdown(void);
void ps3_spu_stop_all(void);
void gx_rsx_set_overlay(bool on);
}
#include "reference_gx.h"

namespace {
constexpr u64 SystemMenuOpen = 0x0131, SystemMenuClose = 0x0132, OverlayDrawBegin = 0x0121, OverlayDrawEnd = 0x0122;
}

namespace ps3::app {
namespace {
constexpr char GamePrefix[] = "/dev_hdd0/game/";
constexpr char InstalledDir[] = "/dev_hdd0/game/DUSK00001";

std::string gameDir = "/app_home";
std::string logsOpen;
volatile bool exitRequested = false;
// The way out runs once, from whichever thread gets there first (the main loop, or the safety thread when the main
// loop is stuck); its start time arms the safety thread's last resort.
std::atomic<bool> leaving{false};
std::atomic<uint64_t> leavingSince{0};
// The main loop's last poll, and who is checking the system's events now (two threads never do at once).
std::atomic<uint64_t> lastPoll{0};
std::atomic_flag checking = ATOMIC_FLAG_INIT;

void checkSystemEvents() {
    if (!checking.test_and_set(std::memory_order_acquire)) {
        cellSysutilCheckCallback();
        checking.clear(std::memory_order_release);
    }
}

void onSystemEvent(u64 status, u64, void*) {
    switch (status) {
    case CELL_SYSUTIL_REQUEST_EXITGAME:
        exitRequested = true;
        break;
    case OverlayDrawBegin:
        // The system draws its menu at our flips with its own programs: the backend reloads ours after it.
        gx_rsx_set_overlay(true);
        break;
    case OverlayDrawEnd:
        gx_rsx_set_overlay(false);
        break;
    case SystemMenuOpen:
    case SystemMenuClose:
        std::printf("Dusklight PS3: XMB menu %s\n", status == SystemMenuOpen ? "opened" : "closed");
        break;
    default:
        break;
    }
}

// The way out, from the XMB's Quit Game or the debug menu. Each step is logged, so a log from a console that
// froze on the way out shows where it stopped.
[[noreturn]] void quitToXmb() {
    if (leaving.exchange(true)) {
        // The other thread is on its way out already: this one waits for the process to end.
        for (;;) {
            sysUsleep(100000);
        }
    }
    leavingSince.store(sysGetSystemTime());
    std::puts("Dusklight PS3: exit: stopping audio");
    ps3_audio_shutdown();
    std::puts("Dusklight PS3: exit: waiting for the RSX to finish");
    // The GP thread drains its ring, the RSX goes idle, then the thread parks: no flip or draw is left in flight.
    ps3_gx_stop();
    std::puts("Dusklight PS3: exit: stopping the SPUs");
    ps3_spu_stop_all();
    std::puts("Dusklight PS3: exit: removing the system callback");
    cellSysutilUnregisterCallback(0);
    std::puts("Dusklight PS3: exit: closing logs, back to the XMB");
    ps3_log_tee_close();
    // Skip static destructors: the DVD worker and game threads are still running.
    sysProcessExit(0);
}

bool isDiscImage(const char* name) {
    if (name[0] == '.') {
        return false; // dotfiles and macOS "._" resource forks left behind by FTP clients
    }
    const char* dot = std::strrchr(name, '.');
    return dot && (strcasecmp(dot, ".rvz") == 0 || strcasecmp(dot, ".iso") == 0 || strcasecmp(dot, ".gcm") == 0);
}

std::string findIn(const std::string& directory) {
    int fd = -1;
    if (cellFsOpendir(directory.c_str(), &fd) != 0) {
        return {};
    }
    std::string found;
    CellFsDirent entry{};
    uint64_t read = 0;
    while (cellFsReaddir(fd, &entry, &read) == 0 && read != 0) {
        if (entry.d_type == CELL_FS_TYPE_DIRECTORY || !isDiscImage(entry.d_name)) {
            continue;
        }
        if (found.empty()) {
            found = directory + "/" + entry.d_name;
        } else {
            std::printf("Dusklight PS3: ignoring extra disc image %s/%s\n", directory.c_str(), entry.d_name);
        }
    }
    cellFsClosedir(fd);
    return found;
}
} // namespace

void init(const char* argv0) {
    // argv[0] is /dev_hdd0/game/<TITLE>/USRDIR/EBOOT.BIN for an installed package.
    if (argv0 && std::strncmp(argv0, GamePrefix, sizeof(GamePrefix) - 1) == 0) {
        const char* title = argv0 + sizeof(GamePrefix) - 1;
        const char* end = std::strchr(title, '/');
        gameDir.assign(argv0, end ? static_cast<size_t>(end - argv0) : std::strlen(argv0));
    } else {
        // Launchers other than the XMB (webMAN's /play.ps3) do not pass the install path in argv[0]: use the
        // folder the package installs to when it is there.
        int dir = -1;
        if (cellFsOpendir(InstalledDir, &dir) == 0) {
            cellFsClosedir(dir);
            gameDir = InstalledDir;
        }
    }

    // One log in the game folder, one at the root of the first USB drive (when one is plugged in).
    for (const auto& logPath : {gameDir + "/log.txt", std::string("/dev_usb000/dusklight_log.txt")}) {
        int fd = -1;
        if (cellFsOpen(logPath.c_str(), CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, &fd, nullptr, 0) == 0) {
            cellFsChmod(logPath.c_str(), 0666);
            if (ps3_log_tee_add(fd)) {
                logsOpen += (logsOpen.empty() ? "" : ", ") + logPath;
            } else {
                cellFsClose(fd);
            }
        }
    }

    cellSysutilRegisterCallback(0, onSystemEvent, nullptr);
    std::printf("Dusklight PS3: game folder %s (argv[0] %s); logging to %s\n", gameDir.c_str(), argv0 ? argv0 : "(none)",
                logsOpen.empty() ? "TTY only" : logsOpen.c_str());
}

const std::string& gameDirectory() {
    return gameDir;
}

std::string findDiscImage() {
    for (const auto& directory : {gameDir, gameDir + "/USRDIR", std::string("/app_home")}) {
        if (auto path = findIn(directory); !path.empty()) {
            return path;
        }
    }
    return {};
}

void showFatalError(const char* message) {
    std::printf("Dusklight PS3: %s\n", message);
    RsxDisplay display;
    if (!display.initialize()) {
        return;
    }
    // The dialog is drawn by the system over our frames, so keep flipping until it closes.
    volatile bool closed = false;
    const unsigned type = CELL_MSGDIALOG_TYPE_SE_TYPE_ERROR | CELL_MSGDIALOG_TYPE_BG_VISIBLE |
        CELL_MSGDIALOG_TYPE_BUTTON_TYPE_OK | CELL_MSGDIALOG_TYPE_DISABLE_CANCEL_OFF;
    if (cellMsgDialogOpen2(type, message, [](int, void* closedFlag) { *static_cast<volatile bool*>(closedFlag) = true; },
                           const_cast<bool*>(&closed), nullptr) != 0) {
        return;
    }
    while (!closed && !exitRequested) {
        cellSysutilCheckCallback();
        display.beginFrame(0xff000000);
        if (!display.present()) {
            break;
        }
    }
    cellMsgDialogAbort();
}

// Like the user's Galaxy port's watchdog. Every quarter second:
// - the main loop has not looked at the system's events for 2 s (stuck in the game): this thread does, so the PS
//   button's menu and its Quit Game still work, and a quit asked for then is carried out from here;
// - a way out that has not ended the process in 3 s (a step that never returns): the process ends now.
void safety() {
    for (;;) {
        sysUsleep(250000);
        const uint64_t now = sysGetSystemTime();
        const uint64_t since = leavingSince.load();
        if (since != 0) {
            if (now - since >= 3000000) {
                std::puts("Dusklight PS3: exit: a step did not return in 3 s; ending the process");
                sysProcessExit(0);
            }
            continue;
        }
        const uint64_t polled = lastPoll.load();
        if (polled != 0 && now - polled >= 2000000) {
            checkSystemEvents();
            if (exitRequested) {
                std::puts("Dusklight PS3: exit: the main loop is stuck; leaving from the safety thread");
                quitToXmb();
            }
        }
    }
}

void poll() {
    static bool started = false;
    if (!started) {
        started = true;
        std::thread(safety).detach();
    }
    lastPoll.store(sysGetSystemTime());
    checkSystemEvents();
    if (exitRequested) {
        quitToXmb();
    }
}

void requestExit() {
    std::puts("Dusklight PS3: exit to the XMB requested from the debug menu");
    exitRequested = true;
}

} // namespace ps3::app
