// The PS3 Lab link (the test rig that drives real consoles): live log lines, a 1 Hz heartbeat with the frame count, milestones and
// a command channel over TCP 40404, for automated runs on a real console. One file holds the implementation.
#define PS3LAB_LINE_MAX 1400 // the perf heartbeat's lines are long
#define PS3LAB_IMPLEMENTATION
#include "ps3lab.h"
