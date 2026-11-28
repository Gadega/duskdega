#include "warp_bridge.hpp"

#include <vector>

#include "d/d_com_inf_game.h"
#include "d/d_menu_window.h"
#include "d/d_meter2_info.h"
#include "f_op/f_op_overlap_mng.h"
#include "dusk/audio/DuskAudioSystem.h"
#include "dusk/audio/DuskDsp.hpp"
#include "dusk/map_loader_definitions.h"

namespace ps3::warp {
namespace {
bool valid(int region) { return region >= 0 && region < static_cast<int>(gameRegions.size()); }
bool valid(int region, int map) {
    return valid(region) && map >= 0 && map < static_cast<int>(gameRegions[region].maps.size());
}
bool valid(int region, int map, int room) {
    return valid(region, map) && room >= 0 && room < static_cast<int>(gameRegions[region].maps[map].mapRooms.size());
}
} // namespace

int regionCount() { return static_cast<int>(gameRegions.size()); }
const char* regionName(int r) { return valid(r) ? gameRegions[r].regionName : ""; }
int mapCount(int r) { return valid(r) ? static_cast<int>(gameRegions[r].maps.size()) : 0; }
const char* mapName(int r, int m) { return valid(r, m) ? gameRegions[r].maps[m].mapName : ""; }
const char* mapFile(int r, int m) { return valid(r, m) ? gameRegions[r].maps[m].mapFile : ""; }
int roomCount(int r, int m) { return valid(r, m) ? static_cast<int>(gameRegions[r].maps[m].mapRooms.size()) : 0; }
int roomNo(int r, int m, int ro) { return valid(r, m, ro) ? gameRegions[r].maps[m].mapRooms[ro].roomNo : 0; }
int pointCount(int r, int m, int ro) {
    return valid(r, m, ro) ? static_cast<int>(gameRegions[r].maps[m].mapRooms[ro].roomPoints.size()) : 0;
}
int point(int r, int m, int ro, int i) {
    if (!valid(r, m, ro)) {
        return 0;
    }
    const auto& points = gameRegions[r].maps[m].mapRooms[ro].roomPoints;
    return i >= 0 && i < static_cast<int>(points.size()) ? points[i] : 0;
}

bool playerLoaded() { return dComIfGp_getPlayer(0) != nullptr; }

bool gameMenuOpen() {
    const dMw_c* menu = dMeter2Info_getMenuWindowClass();
    return (menu != nullptr && menu->mMenuProc != dMw_c::NO_MENU) || dComIfGp_isPauseFlag() != 0;
}

bool sceneChanging() {
    return dComIfGp_isEnableNextStage() || fopOvlpM_IsPeek() || fopOvlpM_IsDoingReq();
}

bool reverb() { return dusk::audio::EnableReverb; }
void setReverb(bool on) { dusk::audio::SetEnableReverb(on); }

const char* currentStage() {
    const char* name = dComIfGp_getStartStageName();
    return name != nullptr ? name : "";
}

void go(const char* file, int point, int room, int layer) {
    dComIfGp_setNextStage(file, static_cast<s16>(point), static_cast<s8>(room), static_cast<s8>(layer));
}

} // namespace ps3::warp
