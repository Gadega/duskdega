#include "replay.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <cell/cell_fs.h>

#include "app_files.hpp"
#include "debug_menu.hpp"
#include "warp_bridge.hpp"

namespace ps3::replay {
namespace {
constexpr u32 Magic = 0x44524331; // "DRC1"
constexpr int Rate = 30;          // game steps a second
constexpr int Settle = 5 * Rate;  // after a scene change the 60 mode is held at 30 for a while: measured from here

struct Header {
    u32 magic, steps, sampleSize;
    ps3::warp::StartState start;
};
struct Place {
    float x, y, z;
};

enum class Mode { Off, Armed, Running };
Mode mode = Mode::Off;
bool recording = false, sawChange = false, measuring = false;
char tag[48] = "";
int wanted = 0, waited = 0;
size_t at = 0;
Header head{};
std::vector<PADStatus> samples;
std::vector<Place> places; // Link, once a second
float worst = 0.0f;

std::string path() {
    return ps3::app::gameDirectory() + "/USRDIR/replay/" + tag + ".rec";
}

bool transfer(int fd, void* data, u64 size, bool write) {
    u64 done = 0;
    const int r = write ? cellFsWrite(fd, data, size, &done) : cellFsRead(fd, data, size, &done);
    return r == 0 && done == size;
}

void save() {
    cellFsMkdir((ps3::app::gameDirectory() + "/USRDIR/replay").c_str(), 0777);
    int fd = -1;
    head.magic = Magic;
    head.steps = static_cast<u32>(samples.size());
    head.sampleSize = sizeof(PADStatus);
    places.resize((samples.size() + Rate - 1) / Rate);
    bool ok = cellFsOpen(path().c_str(), CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, &fd, nullptr, 0) == 0;
    if (ok) {
        ok = transfer(fd, &head, sizeof(head), true) && transfer(fd, samples.data(), samples.size() * sizeof(PADStatus), true) &&
             transfer(fd, places.data(), places.size() * sizeof(Place), true);
        cellFsClose(fd);
        cellFsChmod(path().c_str(), 0666);
    }
    std::printf("lab: recorded %s %u steps %s\n", tag, head.steps, ok ? "saved" : "NOT SAVED");
    ps3::menu::notify(ok ? "REC saved" : "REC could not be saved");
}

bool load() {
    int fd = -1;
    if (cellFsOpen(path().c_str(), CELL_FS_O_RDONLY, &fd, nullptr, 0) != 0) {
        return false;
    }
    bool ok = transfer(fd, &head, sizeof(head), false) && head.magic == Magic && head.sampleSize == sizeof(PADStatus) &&
              head.steps > 0 && head.steps <= 600u * Rate;
    if (ok) {
        samples.resize(head.steps);
        places.resize((head.steps + Rate - 1) / Rate);
        ok = transfer(fd, samples.data(), samples.size() * sizeof(PADStatus), false) &&
             transfer(fd, places.data(), places.size() * sizeof(Place), false);
    }
    cellFsClose(fd);
    return ok;
}

void begin() {
    mode = Mode::Running;
    at = 0;
    worst = 0.0f;
    measuring = false;
    if (recording) {
        samples.clear();
        places.clear();
        samples.reserve(wanted);
        head.start = ps3::warp::startState();
    }
    // Both take the same road: the same random numbers, health and time of day.
    ps3::warp::setStartState(head.start);
    std::printf("lab: %s %s begins after %d steps\n", recording ? "recording" : "replay", tag, waited);
}
} // namespace

bool arm(const char* name, int seconds, bool record) {
    stop("another one was asked for");
    std::snprintf(tag, sizeof(tag), "%s", name);
    for (const char* c = tag; *c != 0; ++c) {
        if (*c == '/' || *c == '.') {
            return false;
        }
    }
    recording = record;
    wanted = seconds * Rate;
    if (record ? seconds < 1 || seconds > 600 : !load()) {
        std::printf("lab: replay failed %s: %s\n", tag, record ? "bad length" : "no recording");
        return true;
    }
    mode = Mode::Armed;
    sawChange = false;
    waited = 0;
    return true;
}

void stop(const char* why) {
    if (mode == Mode::Off) {
        return;
    }
    const bool ran = mode == Mode::Running;
    mode = Mode::Off;
    if (measuring) {
        std::printf("con: > echo BENCH %s twin end\n", tag);
        measuring = false;
    }
    if (ran && recording) {
        save();
    } else if (ran && at >= samples.size()) {
        std::printf("lab: replay done %s %u steps, farthest from the recording %.0f\n", tag, static_cast<unsigned>(at), worst);
    } else {
        std::printf("lab: replay failed %s: %s\n", tag, why);
    }
}

void step(PADStatus& status) {
    if (mode == Mode::Off) {
        return;
    }
    const bool changing = ps3::warp::sceneChanging();
    const bool player = ps3::warp::playerLoaded();
    if (mode == Mode::Armed) {
        ++waited;
        sawChange = sawChange || changing;
        if (!recording) {
            status = {};
        }
        if (!sawChange || changing || !player) {
            if (waited > 100 * Rate) {
                stop("the scene change did not end");
            }
            return;
        }
        begin();
    }
    if (changing || !player) {
        // Loading takes as long as it takes: nothing is taken down or played meanwhile.
        if (!recording) {
            status = {};
        }
        return;
    }
    if (at % Rate == 0) {
        Place p{};
        ps3::warp::playerPosition(&p.x);
        const size_t second = at / Rate;
        if (recording) {
            places.push_back(p);
            const int left = (wanted - static_cast<int>(at)) / Rate;
            if (at == 0 || left % 5 == 0) {
                char text[96];
                std::snprintf(text, sizeof(text), "REC %s: %d s", tag, left);
                ps3::menu::notify(text);
            }
        } else if (second < places.size()) {
            const Place& o = places[second];
            const float d = std::sqrt((p.x - o.x) * (p.x - o.x) + (p.y - o.y) * (p.y - o.y) + (p.z - o.z) * (p.z - o.z));
            worst = std::fmax(worst, d);
            if (second % 5 == 0) {
                std::printf("lab: replay %s at %u s: %.0f from the recording\n", tag, static_cast<unsigned>(second), d);
            }
        }
    }
    if (at == Settle) {
        // The same words the routes send, for the same tools.
        std::printf("con: > echo BENCH %s twin begin\n", tag);
        measuring = true;
    }
    if (recording) {
        samples.push_back(status);
        if (++at >= static_cast<size_t>(wanted)) {
            stop("");
        }
    } else {
        status = samples[at];
        if (++at >= samples.size()) {
            stop("");
        }
    }
}

} // namespace ps3::replay
