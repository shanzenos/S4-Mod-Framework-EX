// Picks where a bot goes while no enemy is in sight: spawn areas, loops around the map, or after the nearest enemy
#pragma once
#include <stdint.h>
#include "NavMesh.h"

enum BrainMode { BRAIN_NONE, BRAIN_POI, BRAIN_ROAM, BRAIN_HUNT };

static const int BRAIN_MAX_POIS = 32;
static const int BRAIN_TRAIL = 6;

struct BrainState
{
    int mode = BRAIN_NONE;
    uint32_t until = 0;            // when the current behavior is rolled again
    int poi = -1;                  // spawn area headed for, or the last one reached
    bool nearing = false;          // the area was out of reach, the goal is as close as the bot can get to it
    uint32_t blocked[BRAIN_MAX_POIS] = {};   // spawn areas found out of reach, skipped until then
    Vec3 goal = { 0, 0, 0 };
    bool hasGoal = false;
    uint32_t legUntil = 0;         // roaming: gives up on the current stretch then
    uint32_t courseAt = 0;         // roaming: next check for a change of course
    uint32_t waitUntil = 0;        // no stretch was found, tries again then
    float heading[2] = { 1, 0 };   // roaming: the general way the bot is going
    int spin = 1;                  // roaming: which way round the middle of the map
    Vec3 trail[BRAIN_TRAIL] = {};  // roaming: recent stretch ends, kept away from
    int trailCount = 0;
    uint32_t contactAt = 0;        // last time an enemy was seen
    uint32_t huntAfter = 0;        // time without contact before hunting
    const char* why = "";          // reason for the last change of behavior
};

// Everyone else in play, for spotting crowded spawn areas and the nearest enemy; teammate bots also
// tell where they are heading so the bot goes somewhere else
struct BrainOther { Vec3 pos; bool enemy; bool human; Vec3 goal; bool hasGoal; };

// Spawn points of the map with the team key each belongs to: clustered into areas, areas that can't be walked
// to from another are left out. Areas off the main part of the map are headed for from the closest point to them.
// Returns the number of areas, open receives how many can be walked to.
int BrainSetMap(const NavMesh* mesh, const Vec3* spawns, const uint8_t* keys, int count, int* open);
// How many areas of the map are only headed for from a point near them
int BrainNearbyAreas();
bool BrainHasMap(const NavMesh* mesh);
// How far apart bots keep while nobody is in sight, 0 to 1: fewer spawn area trips, enemies avoided too, later hunts
void BrainSetSpread(float spread);
// Team key of the bot about to pick a goal, -1 outside team play: other teams' spawn areas are favored
void BrainSetTeam(int key);

void BrainReset(BrainState& b, uint32_t now);
// An enemy was seen
void BrainContact(BrainState& b, uint32_t now);
// The enemy the bot followed is gone from where it was last seen; dir is the way it likely went
void BrainLost(BrainState& b, const float* dir, uint32_t now);
// Roams off along dir for a while, away from a crowd
void BrainEscape(BrainState& b, const float* dir, uint32_t now);

// Where to walk next. atGoal and unreachable tell how walking to the last goal went.
// False when there is nowhere to go right now.
bool BrainGoal(BrainState& b, const NavMesh* mesh, const Vec3& pos, const BrainOther* others, int count,
               bool atGoal, bool unreachable, uint32_t now, Vec3& goal);

const char* BrainModeName(int mode);
