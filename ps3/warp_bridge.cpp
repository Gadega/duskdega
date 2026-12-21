#include "warp_bridge.hpp"

#include <vector>

#include "SSystem/SComponent/c_math.h"
#include "d/d_com_inf_game.h"
#include "f_op/f_op_actor_mng.h"
#include "JSystem/JUtility/JUTGamePad.h"
#include "d/actor/d_a_e_warpappear.h"
#include "d/d_menu_window.h"
#include "d/d_meter2_info.h"
#include "f_op/f_op_overlap_mng.h"
#include "JSystem/JFramework/JFWDisplay.h"
#include "JSystem/JUtility/JUTFader.h"
#include "dusk/audio/DuskAudioSystem.h"
#include "dusk/audio/DuskDsp.hpp"
#include "dusk/map_loader_definitions.h"
#include "dusk/commands.hpp"
#include <cstdio>
#include <cmath>

int ps3_dbg_play_phase = -1, ps3_dbg_play_state = -1;
unsigned ps3_dbg_play_calls = 0;
signed char ps3_dbg_room[64][4];
int ps3_dbg_dump_creates = 0;
int ps3_dbg_alink[8];
extern int ps3_dbg_scnrq_phase, ps3_dbg_scnrq_node_phase, ps3_dbg_scnrq_state, ps3_dbg_ovlp[4];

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

// d_ovlp_fade3.cpp: this wipe stays black for a set time on purpose. Set every tick it counts, read once.
extern "C" int ps3_fade_timed;
int ps3_fade_timed;
extern "C" volatile int ps3_wipe_visible;

// A scene is being loaded behind a fully black (or white) screen. Its steps wait for one another by whole ticks.
bool loadingCovered() {
    static int covered = 0;
    JUTFader* fader = JFWDisplay::getManager() != nullptr ? JFWDisplay::getManager()->getFader() : nullptr;
    const bool now = fader != nullptr && fader->getStatus() == JUTFader::None && sceneChanging() && ps3_fade_timed == 0;
    ps3_fade_timed = 0;
    // A wipe shows a still of the last scene going dark, with no camera: the twin frames may take those too
    // (rsx_backend.c), as long as there is something to see.
    ps3_wipe_visible = fader != nullptr && fader->getStatus() != JUTFader::None && sceneChanging();
    covered = now ? covered + 1 : 0;
    return covered >= 3; // the last picture of the fade is out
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

void console(const char* line) {
    static dusk::CommandState state;
    dusk::runCommand(line, state, [](std::string text) { std::printf("con: %s\n", text.c_str()); });
}

void sceneDebug() {
    JUTFader* fader = JFWDisplay::getManager() != nullptr ? JFWDisplay::getManager()->getFader() : nullptr;
    std::printf("lab: scene debug: scene request phase %d node phase %d state %d; fade fn %d (0 in, 1 wait, 2 out) cc %d "
                "d0 %d d4 %d\n", ps3_dbg_scnrq_phase, ps3_dbg_scnrq_node_phase, ps3_dbg_scnrq_state, ps3_dbg_ovlp[0],
                ps3_dbg_ovlp[1], ps3_dbg_ovlp[2], ps3_dbg_ovlp[3]);
    ps3_dbg_dump_creates = 1;
    std::printf("lab: scene debug: Link create waits: no ground %d, horse start %d (no horse yet %d), ride actor %d, "
                "canoe %d, boar %d; start mode %d point %d scene mode %d; pos %d %d %d room %d\n",
                ps3_dbg_alink[0] & 1, (ps3_dbg_alink[0] >> 1) & 1, (ps3_dbg_alink[0] >> 2) & 1,
                (ps3_dbg_alink[0] >> 3) & 1, (ps3_dbg_alink[0] >> 4) & 1, (ps3_dbg_alink[0] >> 5) & 1, ps3_dbg_alink[1],
                ps3_dbg_alink[2], ps3_dbg_alink[3], ps3_dbg_alink[4], ps3_dbg_alink[5], ps3_dbg_alink[6],
                ps3_dbg_alink[7]);
    for (int i = 0; i < 64; ++i) {
        if (ps3_dbg_room[i][0] != 0) {
            std::printf("lab: scene debug: room %d create phase %d state %d step %d, status 8:%d 20:%d\n", i,
                        ps3_dbg_room[i][1], ps3_dbg_room[i][2], ps3_dbg_room[i][3],
                        dComIfGp_roomControl_checkStatusFlag(i, 8) ? 1 : 0, dComIfGp_roomControl_checkStatusFlag(i, 0x20) ? 1 : 0);
        }
    }
    std::printf("lab: scene debug: play create phase %d state %d calls %u; overlap doing %d done %d peek %d; "
                "next stage %d; pause %d; fader status %d; player %p\n",
                ps3_dbg_play_phase, ps3_dbg_play_state, ps3_dbg_play_calls, fopOvlpM_IsDoingReq(), fopOvlpM_IsDone(),
                fopOvlpM_IsPeek(), dComIfGp_isEnableNextStage(), dComIfGp_isPauseFlag(),
                fader != nullptr ? static_cast<int>(fader->getStatus()) : -1, static_cast<void*>(dComIfGp_getPlayer(0)));
}

int currentRoom() {
    return dComIfGp_getPlayer(0) != nullptr ? dComIfGp_roomControl_getStayNo() : -1;
}

StartState startState() { return {dComIfGs_getTime(), dComIfGs_getLife(), dComIfGs_getDate()}; }

void setStartState(const StartState& s) {
    dComIfGs_setTime(s.time);
    dComIfGs_setLife(s.life);
    dComIfGs_setDate(s.date);
    cM_initRnd(100, 100, 100);
    cM_initRnd2(100, 100, 100);
}

// Lab: one line per actor in the scene (process name number, room, position), for finding an object seen on screen.
void logActors() {
    const auto* player = dComIfGp_getPlayer(0);
    if (player != nullptr) {
        std::printf("lab: actors: player at %.0f %.0f %.0f room %d\n", player->current.pos.x, player->current.pos.y,
                    player->current.pos.z, fopAcM_GetRoomNo(player));
    }
    if (const auto* view = dComIfGd_getView()) {
        std::printf("lab: actors: camera near %.1f far %.1f\n", view->near_, view->far_);
    }
    static int count;
    count = 0;
    fopAcM_Search(
        [](void* p, void*) -> void* {
            auto* actor = static_cast<fopAc_ac_c*>(p);
            std::printf("lab: actor %03x room %d at %.0f %.0f %.0f param %08x\n", static_cast<unsigned>(fopAcM_GetName(actor)) & 0xFFF,
                        fopAcM_GetRoomNo(actor), actor->current.pos.x, actor->current.pos.y, actor->current.pos.z,
                        static_cast<unsigned>(fopAcM_GetParam(actor)));
            ++count;
            return nullptr;
        },
        nullptr);
    std::printf("lab: actors: %d\n", count);
}

// Lab: turns a scene switch on (to see what an event shows).
void switchOn(int no, int room) {
    dComIfGs_onSwitch(no, room);
    std::printf("lab: switch %d of room %d on\n", no, room);
}

// Lab: for every actor of process name `proc`, turns on the switch its parameters name in bits 8-15 (E_WAP's draw switch).
void actorSwitchOn(int proc) {
    static int want;
    want = proc;
    fopAcM_Search(
        [](void* p, void*) -> void* {
            auto* actor = static_cast<fopAc_ac_c*>(p);
            if (fopAcM_GetName(actor) == want) {
                const int sw = (fopAcM_GetParam(actor) >> 8) & 0xFF;
                if (sw != 0xFF) {
                    switchOn(sw, fopAcM_GetRoomNo(actor));
                }
            }
            return nullptr;
        },
        nullptr);
}

// Lab: the materials of the twilight portal (E_WAP): TEV and indirect stages, textures and their formats.
void logWapMaterials() {
    fopAcM_Search(
        [](void* p, void*) -> void* {
            auto* actor = static_cast<fopAc_ac_c*>(p);
            if (fopAcM_GetName(actor) != fpcNm_E_WAP_e) {
                return nullptr;
            }
            auto* wap = static_cast<e_warpappear_class*>(p);
            if (wap->model == nullptr) {
                return nullptr;
            }
            J3DModelData* data = wap->model->getModelData();
            for (u16 m = 0; m < data->getMaterialNum(); ++m) {
                J3DMaterial* mat = data->getMaterialNodePointer(m);
                J3DTevBlock* tev = mat->getTevBlock();
                J3DIndBlock* ind = mat->getIndBlock();
                std::printf("lab: wap material %u: %u TEV stages, %u indirect stages, textures", m,
                            tev ? tev->getTevStageNum() : 0, ind ? ind->getIndTexStageNum() : 0);
                for (u32 t = 0; tev != nullptr && t < 8; ++t) {
                    const u16 no = tev->getTexNo(t);
                    if (no != 0xFFFF && data->getTexture() != nullptr && no < data->getTexture()->getNum()) {
                        const ResTIMG* img = data->getTexture()->getResTIMG(no);
                        std::printf(" %u:fmt%u %ux%u", no, img->format, img->width, img->height);
                    }
                }
                std::printf("\n");
            }
            return nullptr;
        },
        nullptr);
}

// The GameCube's soft reset (the console's `reset` command): the game goes back to its title screen.
void softReset() {
    JUTGamePad::C3ButtonReset::sResetSwitchPushing = true;
    std::printf("lab: soft reset to the title screen\n");
}

// Lab: the textures of the title screen's model (the logo), when its archive is loaded.
void logTitleTextures() {
    auto* data = dComIfG_getObjectResInfo("Title") != nullptr
                     ? static_cast<J3DModelData*>(dComIfG_getObjectRes("Title", 10))
                     : nullptr;
    if (data == nullptr || data->getTexture() == nullptr) {
        std::printf("lab: title model not loaded\n");
        return;
    }
    J3DTexture* tex = data->getTexture();
    JUTNameTab* names = data->getTextureName();
    for (u16 i = 0; i < tex->getNum(); ++i) {
        const ResTIMG* img = tex->getResTIMG(i);
        std::printf("lab: title texture %u %s: format %u, %ux%u, %u levels\n", i,
                    names != nullptr ? names->getName(i) : "?", img->format, img->width, img->height,
                    img->mipmapCount);
    }
}

// Lab: a map of the loaded collision around the player, one character a cell: '~' water over ground, '.' ground,
// ' ' nothing, '@' the player. Water cells are also listed with their surface height.
void logWater(int half, int step) {
    fopAc_ac_c* player = dComIfGp_getPlayer(0);
    if (player == nullptr) {
        std::puts("lab: water: no player");
        return;
    }
    const cXyz at = player->current.pos;
    const int n = half * 2 / step + 1;
    std::printf("lab: water map around (%.0f %.0f %.0f), %d cells of %d, x to the right, z down\n", at.x, at.y, at.z,
                n, step);
    std::vector<char> row(n + 1);
    int found = 0;
    for (int j = 0; j < n; ++j) {
        const float z = at.z - half + j * step;
        for (int i = 0; i < n; ++i) {
            const float x = at.x - half + i * step;
            cXyz top(x, at.y + 20000.0f, z);
            char c = ' ';
            if (fopAcM_gc_c::gndCheck(&top)) {
                const float g = fopAcM_gc_c::mGroundY;
                c = '.';
                cXyz w(x, g + 400.0f, z);
                if (fopAcM_wt_c::waterCheck(&w) && fopAcM_wt_c::getWaterY() > g + 1.0f) {
                    c = '~';
                    if (found++ < 400 && (i % 2 == 0) && (j % 2 == 0)) {
                        std::printf("lab: water at %.0f %.0f %.0f, ground %.0f\n", x, fopAcM_wt_c::getWaterY(), z, g);
                    }
                }
            }
            if (std::abs(x - at.x) < step * 0.5f && std::abs(z - at.z) < step * 0.5f) {
                c = '@';
            }
            row[i] = c;
        }
        row[n] = 0;
        std::printf("lab: wm %03d |%s|\n", j, row.data());
    }
    std::printf("lab: water cells %d\n", found);
}

void playerPosition(float out[3]) {
    const auto* player = dComIfGp_getPlayer(0);
    out[0] = player != nullptr ? player->current.pos.x : 0.0f;
    out[1] = player != nullptr ? player->current.pos.y : 0.0f;
    out[2] = player != nullptr ? player->current.pos.z : 0.0f;
}

} // namespace ps3::warp
