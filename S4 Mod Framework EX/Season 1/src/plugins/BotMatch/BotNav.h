// Moves a bot along navmesh paths toward a goal position
#pragma once
#include <stdint.h>
#include <vector>
#include "NavMesh.h"

struct BotNavState
{
    std::vector<NavPoint> path;
    size_t next = 0;           // waypoint being walked to
    int goalNode = -1;
    bool complete = false;     // the path reaches the goal's node
    Vec3 goalPos = { 0, 0, 0 };   // goal position the path was made for
    uint32_t checkAt = 0;      // next time the goal is looked at again
    uint32_t pathAt = 0;       // when the current path was made
    bool repathDue = false;    // a new path is wanted as soon as a search is free
    uint32_t jumpAt = 0;
    uint32_t stuckAt = 0;
    bool jumped = false;       // the jump for the current waypoint was done
    Vec3 stuckPos = { 0, 0, 0 };
    int stuckCount = 0;        // progress checks in a row without moving
    uint32_t breakSince = 0;   // when the bot started hitting a blocking object
    std::vector<uint64_t> avoid;   // edges (from << 32 | to) left out of paths for a while
    uint32_t avoidUntil = 0;
    Vec3 quickPos = { 0, 0, 0 };   // position at the last short movement check
    uint32_t quickAt = 0;
    uint32_t lastStep = 0;     // last NavStep call
    bool walking = false;      // set by the caller while it sends move input
    bool still = false;        // ran in place during the last short check
    bool attacked = false;     // the last step asked the bot to hit what blocks it
    uint32_t escapeUntil = 0;  // stepping aside from a wall until then
    float escapeDir[2] = { 0, 0 };
    int escapes = 0;           // times it stepped aside on the way to the current waypoint
    Vec3 escapeSpot = { 0, 0, 0 };   // where the recent steps aside started
    int spotEscapes = 0;       // steps aside around escapeSpot, whatever waypoint they were for
    uint32_t spotAt = 0;       // last step aside around escapeSpot
    int escapeSide = 1;        // side tried first, flips after each try
    float room = 0.0f;         // last measured clear way ahead, from roomPos
    Vec3 roomPos = { 0, 0, 0 };
    uint32_t roomAt = 0;       // measured again after this
    size_t roomNext = 0;       // waypoint it was measured toward
    Vec3 slipPos = { 0, 0, 0 };   // where the long movement check started
    uint32_t slipWalk = 0;     // time walked since then
    uint32_t sideUntil = 0;    // walking sideways out of a tight spot until then
    float sideDir[2] = { 0, 0 };
    int sideFlip = 1;          // side tried first, flips after each try
    int sideTries = 0;         // long checks in a row that found the bot barely moved
    int team = -1;             // routes stay out of areas that kill this team, -1 ignores them
    uint32_t flyAt = 0;        // when a jump pad launched the bot, 0 while on the ground
    uint32_t flySample = 0;    // last height sample of the flight
    float flyY = 0.0f;
    float flyTop = 0.0f;       // highest point of the flight so far
    Vec3 flyFrom = { 0, 0, 0 };   // where the launch started
    int flyPad = -1;           // jump pad that launched the bot off its path, -1 for one on it
    float flyDir[2] = { 0, 0 };   // way that pad throws the bot, zero for one that keeps its own run
    bool wallJumps = false;    // set by the caller: paths may kick off walls
    uint32_t wjAt = 0;         // when the caller started a wall jump for the current waypoint, 0 for none
    uint64_t wjTry = 0;        // the wall jump last asked for
    uint64_t wjKey = 0;        // the wall jump wjFails counts for
    int wjFails = 0;
    float heading[2] = { 0, 0 };   // last way it was steered, kept while the waypoint is nearly straight above or below
    uint32_t nearAt = 0;       // when it came within reach of the current waypoint, 0 while further off
    size_t nearNext = 0;
    uint32_t hoverAt = 0;      // last time it got closer in height to a waypoint it stands right over or under, 0 for none
    size_t hoverNext = 0;
    float hoverGap = 0.0f;
    float spinDir[2] = { 0, 0 };   // last move direction the caller sent along the path
    uint32_t spinLast = 0;     // when that was sent
    uint32_t spinAt = 0;       // start of the current turning check
    Vec3 spinPos = { 0, 0, 0 };   // where that check started
    float spinTurn = 0.0f;     // radians turned since then
    bool spinDue = false;      // kept turning on one spot, the next step walks it away from there
    bool spinNear = false;     // that spot was right by the goal or a waypoint, so it doesn't walk away
};

struct NavSteer
{
    float dir[3] = { 0, 0, 0 };   // horizontal direction to move in
    bool jump = false;
    bool attack = false;          // hit whatever is in the way
    bool breaking = false;        // the thing to hit is a destructible object on the path
    Vec3 aim = { 0, 0, 0 };       // where to face when attacking
    bool onPath = false;          // false means no path was found, dir points straight at the goal
    bool atGoal = false;          // reached the last waypoint
    bool escaped = false;         // started stepping aside from a wall this step
    bool gaveUp = false;          // left the current stretch out of the path this step
    bool leftOut = false;         // that stretch held up bots so often that all bots leave it out for a while
    bool sidestep = false;        // started walking sideways out of a tight spot this step, dir points that way
    bool spun = false;            // broke out of turning on one spot this step, dir points away from it
    bool flying = false;          // in the air off a jump pad, only steer toward dir
    bool launched = false;        // a jump pad launched the bot this step
    bool landed = false;          // came down from a jump pad this step
    bool wallJump = false;        // at a wall jump's take-off: jump at the wall along dir, then kick off toward land
    Vec3 land = { 0, 0, 0 };
    float room = 0.0f;            // how far the path runs on nearly straight and clear of walls, 0 while held up
    bool leap = false;            // a jump, fall or jump pad lies just ahead: face along dir into it, don't fight
    bool leapRun = false;         // and run into it, it throws the bot far
};

// The caller started the wall jump a step asked for
void NavWallJumped(BotNavState& st, uint32_t now);

// Clears shared stuck edges (new half)
void NavForgetFailures();

// Remembers a map-death spot (wire, pit) so paths avoid it; call on non-fight deaths
void NavNoteDanger(const Vec3& pos, uint32_t now);

// A straight walk between two foot positions passes no map collision at the body's middle or shoulders
bool NavClear(const Vec3& a, const Vec3& b);

// Path searches NavStep may run until the next call, the rest wait for a later frame
void NavBeginFrame(int searches);

// pos and goal are actor positions in game units, now is a millisecond clock.
// team keeps paths out of areas that kill that team, -1 ignores them.
NavSteer NavStep(BotNavState& st, const NavMesh* mesh, const Vec3& pos, const Vec3& goal, uint32_t now, int team = -1);

// The caller moved the bot along dir this step. True when it keeps turning round on one spot;
// the next NavStep then walks it away from there and routes anew.
bool NavMoved(BotNavState& st, const float* dir, const Vec3& pos, uint32_t now);

// The jump pad the actor stands on, -1 for none
int NavPadAt(const NavMesh* mesh, const Vec3& pos);
