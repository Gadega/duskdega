#pragma once

// The warp table (dusk/map_loader_definitions.h) and the stage change, behind plain functions: they need the
// game's headers and build flags, which the PS3 front end (debug_menu.cpp) does not use.
namespace ps3::warp {

int regionCount();
const char* regionName(int region);
int mapCount(int region);
const char* mapName(int region, int map);
const char* mapFile(int region, int map);
int roomCount(int region, int map);
int roomNo(int region, int map, int room);
int pointCount(int region, int map, int room);
int point(int region, int map, int room, int index);

// Whether Link is in the world (a save is loaded): warping from the title screen is not safe.
bool playerLoaded();
// A game menu is up (item ring, map, collection, pause): a stage change from inside one leaves the game stuck on a
// black screen, so the debug menu refuses to warp then. Also names the stage the game is in.
bool gameMenuOpen();
// A stage change is asked for or its transition (fade, overlap) is running.
bool sceneChanging();
bool loadingCovered(); // once per tick
// The audio mixer's reverb (A/B for its cost on the PPU).
bool reverb();
void setReverb(bool on);
const char* currentStage();
// dComIfGp_setNextStage: the change happens at the game's next scene step. Main thread.
void go(const char* file, int point, int room, int layer);

// One of the game's console commands (dusk/commands.cpp: tp, warp, spawn, camera, time, heal, list, ...). The
// answer goes to the log as "con: ..." lines. Main thread.
void console(const char* line);
// One line on the state of a scene change, for a change that does not finish.
void sceneDebug();
// The room Link is in (-1 without a player).
int currentRoom();

// What a replayed run has to start from besides the scene itself. setStartState also restarts the random numbers.
struct StartState {
    float time;
    unsigned short life, date;
};
StartState startState();
void setStartState(const StartState& s);
// Link's position (zeros without a player).
void playerPosition(float out[3]);
void logActors();
void switchOn(int no, int room);
void actorSwitchOn(int proc);
void logWapMaterials();
void softReset();
// Lab: water and ground around the player (half: half the side, step: cell size, both in game units).
void logWater(int half, int step);
void logTitleTextures();

} // namespace ps3::warp
