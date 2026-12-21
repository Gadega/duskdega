// Where the main thread's frame goes (Dusklight PS3 profiler).
//
// Two kinds of entries share one stack, so every tick is charged once ("exclusive" time):
//  - processes: each game object's update and draw (fpcEx_Execute / fpcDw_Execute), by profile name;
//  - zones: the code's Tracy ZoneScoped markers and the painter's GX_DEBUG_GROUP stages (see the PS3 block in
//    .ps3-sdk/tracy/public/tracy/Tracy.hpp), by name.
// The perf heartbeat (ps3/reference_gx.c) prints the most expensive of each every two seconds. Main thread only: the
// hooks do nothing on other threads (audio, DVD, GP).
#include <algorithm>
#include <cstdio>
#include <cstring>

#include <tracy/Tracy.hpp>

#define PROCS_DUMP_NAMES 1
#include "f_pc/f_pc_name.h"

extern "C" unsigned long long ps3_perf_now(void);

namespace {
constexpr int MaxProfiles = 1024; // process profile names are small numbers (fpcNm_*)
constexpr int MaxDepth = 64;

thread_local bool mainThread = false;

struct Cost {
    unsigned long long exec = 0, draw = 0;
    unsigned execCalls = 0, drawCalls = 0;
};
Cost costs[MaxProfiles];

Ps3ZoneSite* sites = nullptr; // every zone site seen, linked on first use

struct Entry {
    Ps3ZoneSite* site; // null: a process
    short profname;
    bool draw;
    unsigned long long since; // when this entry's own time last started counting
};
Entry stack[MaxDepth];
int depth = 0;

void charge(const Entry& e, unsigned long long now) {
    const auto t = now - e.since;
    if (e.site != nullptr) {
        e.site->ticks += t;
    } else if (e.profname >= 0 && e.profname < MaxProfiles) {
        (e.draw ? costs[e.profname].draw : costs[e.profname].exec) += t;
    }
}

void push(const Entry& e) {
    if (depth > 0 && depth <= MaxDepth) {
        charge(stack[depth - 1], e.since);
    }
    if (depth < MaxDepth) {
        stack[depth] = e;
    }
    ++depth;
}

void pop() {
    const auto now = ps3_perf_now();
    if (depth <= 0) {
        return;
    }
    --depth;
    if (depth < MaxDepth) {
        charge(stack[depth], now);
    }
    if (depth > 0 && depth <= MaxDepth) {
        stack[depth - 1].since = now;
    }
}

const char* procName(int id) {
    const char* n = GetProcName(static_cast<unsigned>(id));
    if (n == nullptr) {
        return "?";
    }
    return std::strncmp(n, "fpcNm_", 6) == 0 ? n + 6 : n;
}

// Zone names are __PRETTY_FUNCTION__ ("virtual void dGrass_packet_c::draw()"): the class and function are enough.
const char* zoneName(const char* n) {
    static char shortName[64];
    const char* paren = std::strchr(n, '(');
    if (paren != nullptr && paren != n && std::strstr(n, "::") != nullptr && std::strchr(n, ':') > n && n[std::strlen(n) - 1] == ')' && std::strncmp(n, "fpc", 3) != 0) {
        const char* start = paren;
        while (start > n && start[-1] != ' ') {
            --start;
        }
        const size_t len = std::min<size_t>(paren - start, sizeof(shortName) - 1);
        std::memcpy(shortName, start, len);
        shortName[len] = 0;
        n = shortName;
    }
    if (std::strncmp(n, "dComIfGd_", 9) == 0) {
        return n + 9;
    }
    return n;
}
} // namespace

extern "C" { extern volatile int ps3_opt_zones; }
extern "C" void ps3_profile_set_main_thread(void) {
    mainThread = true;
}

// Where the main thread is, for the stall report (ps3_gx_stall_report): the processes it is inside, outermost first,
// each (kind << 16) | profile name, kind 0 runs, 1 draws, 2 is created, 3 is deleted.
extern "C" {
volatile int ps3_where[8];
volatile int ps3_where_depth;
volatile int ps3_where_step; // a finer mark inside one process (set where a hang is chased)
}
extern "C" void ps3_where_push(short profname, int kind) {
    if (!mainThread) {
        return;
    }
    const int d = ps3_where_depth;
    if (d < 8) {
        ps3_where[d] = (kind << 16) | static_cast<unsigned short>(profname);
    }
    ps3_where_depth = d + 1;
}
extern "C" void ps3_where_pop(void) {
    if (mainThread && ps3_where_depth > 0) {
        ps3_where_depth = ps3_where_depth - 1;
    }
}

extern "C" void ps3_proc_begin(short profname, int draw) {
    ps3_where_push(profname, draw != 0);
    if (!mainThread || !ps3_opt_zones) {
        return;
    }
    push({nullptr, profname, draw != 0, ps3_perf_now()});
    if (profname >= 0 && profname < MaxProfiles) {
        (draw ? costs[profname].drawCalls : costs[profname].execCalls)++;
    }
}

extern "C" void ps3_proc_end(void) {
    ps3_where_pop();
    if (mainThread && ps3_opt_zones) {
        pop();
    }
}

extern "C" { volatile int ps3_opt_zones = 0; } // lab: 1 times the zones and objects (up to 1 ms a frame where there are many particles)
extern "C" int ps3_zone_enter(Ps3ZoneSite* site) {
    if (!mainThread || !ps3_opt_zones) {
        return 0;
    }
    if (!site->linked) {
        site->linked = true;
        site->next = sites;
        sites = site;
    }
    site->calls++;
    push({site, 0, false, ps3_perf_now()});
    return 1;
}

extern "C" void ps3_zone_leave(void) {
    pop();
}

// Once a turn of the main loop: what a frame of over 150 ms was spent on (opt zones 1).
extern "C" void ps3_gp_frame_parts(char* out, unsigned size);
extern "C" volatile int ps3_opt_longframe;
volatile int ps3_opt_longframe = 150; // lab: names the parts of each frame longer than this many ms
extern "C" void ps3_profile_long_frame(void) {
    static uint64_t last = 0;
    static uint64_t zoneWas[512], procWas[MaxProfiles];
    const uint64_t now = ps3_perf_now();
    const double ms = 1.0 / 79800.0;
    const bool report = last != 0 && (now - last) * ms > ps3_opt_longframe;
    char gp[300];
    ps3_gp_frame_parts(gp, sizeof(gp));
    const double least = ps3_opt_longframe < 100 ? 0.8 : 3.0;
    // What each part takes in a frame, as a running mean: the report names the parts above theirs.
    static float zoneMean[512], procMean[MaxProfiles];

    if (!ps3_opt_zones) {
        last = 0;
        return;
    }
    int n = 0;
    for (Ps3ZoneSite* s = sites; s != nullptr; s = s->next) {
        ++n;
    }
    struct Part {
        const char* name;
        double ms, mean;
    };
    static Part parts[512 + MaxProfiles];
    static char names[64][48];
    int count = 0, k = n;
    for (Ps3ZoneSite* s = sites; s != nullptr; s = s->next) {
        --k; // the list grows at its head: the place from the tail stays
        if (k < 512) {
            const double took = s->ticks > zoneWas[k] ? (s->ticks - zoneWas[k]) * ms : 0.0;
            if (report && took - zoneMean[k] > least && count < 64) {
                std::snprintf(names[count], sizeof(names[0]), "%s", zoneName(s->name));
                parts[count] = {names[count], took, zoneMean[k]};
                ++count;
            } else if (!report) {
                zoneMean[k] += (static_cast<float>(took) - zoneMean[k]) * 0.1f;
            }
            zoneWas[k] = s->ticks;
        }
    }
    for (int i = 0; i < MaxProfiles; ++i) {
        const uint64_t t = costs[i].exec + costs[i].draw;
        const double took = t > procWas[i] ? (t - procWas[i]) * ms : 0.0;
        if (report && took - procMean[i] > least && count < 64) {
            std::snprintf(names[count], sizeof(names[0]), "object %s", procName(i));
            parts[count] = {names[count], took, procMean[i]};
            ++count;
        } else if (!report) {
            procMean[i] += (static_cast<float>(took) - procMean[i]) * 0.1f;
        }
        procWas[i] = t;
    }
    if (report) {
        std::sort(parts, parts + count, [](const Part& a, const Part& b) { return a.ms - a.mean > b.ms - b.mean; });
        char line[700];
        int len = std::snprintf(line, sizeof(line), "lab: long frame: %.0f ms:", (now - last) * ms);
        for (int i = 0; i < count && i < 14 && len < static_cast<int>(sizeof(line)) - 70; ++i) {
            len += std::snprintf(line + len, sizeof(line) - len, " %s %.1f (%.1f);", parts[i].name, parts[i].ms, parts[i].mean);
        }
        std::puts(line);
        std::printf("lab: long frame: the GP's:%s\n", gp);
    }
    last = now;
}

// Prints and clears: the top processes (update + draw) and the top zones, in ms per frame.
extern "C" void ps3_game_profile_report(unsigned n, unsigned frames, unsigned long long ticksPerMs) {
    if (frames == 0 || ticksPerMs == 0) {
        return;
    }
    const double perFrame = 1.0 / (static_cast<double>(ticksPerMs) * frames);
    static int order[MaxProfiles];
    int count = 0;
    double total = 0;
    for (int i = 0; i < MaxProfiles; ++i) {
        if (costs[i].exec + costs[i].draw != 0) {
            order[count++] = i;
            total += (costs[i].exec + costs[i].draw) * perFrame;
        }
    }
    std::sort(order, order + count, [](int a, int b) {
        return costs[a].exec + costs[a].draw > costs[b].exec + costs[b].draw;
    });
    char line[1300];
    int len = std::snprintf(line, sizeof(line),
                            "perf %u: game objects ms/frame (update+draw, %d types, %.1f total):", n, count, total);
    for (int k = 0; k < count && k < 14 && len < static_cast<int>(sizeof(line)) - 64; ++k) {
        const Cost& c = costs[order[k]];
        len += std::snprintf(line + len, sizeof(line) - len, " %s %.2f+%.2f", procName(order[k]), c.exec * perFrame,
                             c.draw * perFrame);
    }
    std::puts(line);

    static Ps3ZoneSite* sorted[512];
    int nz = 0;
    double zoneTotal = 0;
    for (Ps3ZoneSite* s = sites; s != nullptr && nz < 512; s = s->next) {
        if (s->ticks != 0) {
            sorted[nz++] = s;
            zoneTotal += s->ticks * perFrame;
        }
    }
    std::sort(sorted, sorted + nz, [](const Ps3ZoneSite* a, const Ps3ZoneSite* b) { return a->ticks > b->ticks; });
    len = std::snprintf(line, sizeof(line), "perf %u: code zones ms/frame (own time, %d zones, %.1f total):", n, nz,
                        zoneTotal);
    for (int k = 0; k < nz && k < 34 && len < static_cast<int>(sizeof(line)) - 80; ++k) {
        len += std::snprintf(line + len, sizeof(line) - len, " %s %.2f(x%u)", zoneName(sorted[k]->name),
                             sorted[k]->ticks * perFrame, sorted[k]->calls / frames);
    }
    std::puts(line);

    std::memset(costs, 0, sizeof(costs));
    for (Ps3ZoneSite* s = sites; s != nullptr; s = s->next) {
        s->ticks = 0;
        s->calls = 0;
    }
}

// Painter stages for the debug menu's "Skip stage": the GX_DEBUG_GROUP sites seen so far, newest first.
namespace {
Ps3ZoneSite* paintStage(int index) {
    int i = 0;
    for (Ps3ZoneSite* s = sites; s != nullptr; s = s->next) {
        if (s->paint) {
            if (i == index) {
                return s;
            }
            ++i;
        }
    }
    return nullptr;
}
} // namespace

extern "C" int ps3_paint_stage_count(void) {
    int n = 0;
    for (Ps3ZoneSite* s = sites; s != nullptr; s = s->next) {
        n += s->paint ? 1 : 0;
    }
    return n;
}

extern "C" const char* ps3_paint_stage_name(int index) {
    Ps3ZoneSite* s = paintStage(index);
    return s != nullptr ? zoneName(s->name) : "";
}

extern "C" int ps3_paint_stage_skipped(int index) {
    Ps3ZoneSite* s = paintStage(index);
    return s != nullptr && s->skip;
}

extern "C" void ps3_paint_stage_set_skip(int index, int skip) {
    if (Ps3ZoneSite* s = paintStage(index)) {
        s->skip = skip != 0;
    }
}

// The skipped stages as one line ("none" when none), for the settings in the log.
extern "C" const char* ps3_paint_stages_skipped(void) {
    static char line[256];
    int len = 0;
    line[0] = 0;
    for (Ps3ZoneSite* s = sites; s != nullptr && len < static_cast<int>(sizeof(line)) - 40; s = s->next) {
        if (s->paint && s->skip) {
            len += std::snprintf(line + len, sizeof(line) - len, "%s%s", len ? " " : "", zoneName(s->name));
        }
    }
    return len ? line : "none";
}

// ---- RSX stages: names for the ids the renderer times (ps3/rsx_backend.c) -----------------------------------------
extern "C" volatile int ps3_opt_gpuprof;
extern "C" void GXPs3Stage(unsigned id);
namespace {
constexpr int MaxStages = 96;
const char* stageNames[MaxStages] = {"(between stages)"};
int stageCount = 1;
} // namespace

extern "C" void ps3_stage_mark(Ps3ZoneSite* site) {
    if (!ps3_opt_gpuprof) {
        return;
    }
    int id = 0;
    if (site != nullptr) {
        // By name: the same stage can have several sites.
        for (id = 1; id < stageCount && std::strcmp(stageNames[id], site->name) != 0; ++id) {
        }
        if (id == stageCount) {
            if (stageCount == MaxStages) {
                return;
            }
            stageNames[stageCount++] = site->name;
        }
    }
    GXPs3Stage(static_cast<unsigned>(id));
}

extern "C" const char* ps3_stage_name(int id) {
    return id >= 0 && id < stageCount ? zoneName(stageNames[id]) : id == 100 ? "EFB->XFB copy" : id == 101 ? "present" : id == 98 ? "FLIP" : id == 97 ? "texture copies between stages" : "?";
}
