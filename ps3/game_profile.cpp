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

const char* zoneName(const char* n) {
    if (std::strncmp(n, "dComIfGd_", 9) == 0) {
        return n + 9;
    }
    return n;
}
} // namespace

extern "C" void ps3_profile_set_main_thread(void) {
    mainThread = true;
}

extern "C" void ps3_proc_begin(short profname, int draw) {
    if (!mainThread) {
        return;
    }
    push({nullptr, profname, draw != 0, ps3_perf_now()});
    if (profname >= 0 && profname < MaxProfiles) {
        (draw ? costs[profname].drawCalls : costs[profname].execCalls)++;
    }
}

extern "C" void ps3_proc_end(void) {
    if (mainThread) {
        pop();
    }
}

extern "C" int ps3_zone_enter(Ps3ZoneSite* site) {
    if (!mainThread) {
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
    char line[1100];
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
    for (int k = 0; k < nz && k < 20 && len < static_cast<int>(sizeof(line)) - 72; ++k) {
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
