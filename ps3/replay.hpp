#pragma once

#include <dolphin/pad.h>

// Lab: what a player does with the pad, kept per game step and played back later, so a benchmark moves through the
// world the way a person does. Counted from the first game step after the scene change of the next warp, never by the
// clock: loading times and the frame rate do not shift it.
namespace ps3::replay {

// "rec <tag> <seconds>" and "replay <tag>": wait for the next scene change to end, then start.
bool arm(const char* tag, int seconds, bool record);
// The armed or running one ends here (a failed warp, "replaystop"); a recording is saved.
void stop(const char* why);
// Every pad read of the game (one per game step), port 0, main thread: takes the state down, or puts the recorded one
// in its place.
void step(PADStatus& status);

} // namespace ps3::replay
