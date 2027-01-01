#include <math.h>
#include "BotNav.h"
#include "MapNav.h"

static const float FOOT_OFFSET   = 0.0f;     // actor position minus floor height
static const float ARRIVE_RADIUS = 80.0f;
static const float ARRIVE_HEIGHT = 250.0f;   // how close in height a jump or fall must end to count
static const uint32_t CHECK_MS   = 400;
static const uint32_t REPATH_MS  = 3000;
static const uint32_t JUMP_COOLDOWN_MS = 1000;
static const uint32_t STUCK_MS   = 500;
static const float STUCK_MOVE    = 30.0f;
static const float BREAK_REACH   = 260.0f;   // how close a bot gets before hitting an object in its way
static const uint32_t BREAK_GIVE_UP_MS = 8000;
static const uint32_t AVOID_MS   = 10000;
static const uint32_t FAIL_RETRY_MS = 1000;
static const float REACH_HEIGHT  = 200.0f;   // goal height above the bot it can still hit from the floor
static const float UNDER_REACH   = 300.0f;   // how far beside an unreachable goal the bot still hits and jumps up at it
static const float UNREACHABLE_MOVE = 400.0f; // how far an unreachable goal moves before it is routed again
static const float GOAL_MOVE     = 150.0f;   // how far a reachable goal moves before it is routed again
static const float GOAL_SWITCH   = 500.0f;   // how far a goal jumps before it is routed again at once
static const uint32_t QUICK_MS   = 250;      // short check for running in place
static const float QUICK_MOVE    = 15.0f;
static const float AIM_AHEAD     = 120.0f;
static const float TIGHT_RADIUS  = 30.0f;    // waypoint distance that always counts as reached
static const float BODY_HEIGHT   = 80.0f;    // height above the feet of the walk line checks
static const float SHOULDER      = 36.0f;
static const float PROBE_REACH   = 150.0f;   // how far a free direction must be open to step aside into it
static const uint32_t ESCAPE_MS  = 450;
static const float    SPOT_RADIUS = 200.0f;  // steps aside this close together count as the same spot
static const uint32_t SPOT_MS    = 6000;     // and this soon after each other
static const float RUN_LOOK      = 900.0f;   // furthest the clear way ahead is measured
static const float RUN_BEND      = 0.9f;     // cosine of the sharpest bend the way ahead may take
static const uint32_t ROOM_MS    = 120;
static const uint32_t SLIP_MS    = 1800;     // walking time of the long check for barely moving
static const float SLIP_MOVE     = 70.0f;
static const uint32_t SLIP_GAP_MS = 3000;    // a longer break from walking starts the long check over
static const uint32_t SIDE_MS    = 700;      // how long it walks sideways out of a tight spot
static const float SIDE_REACH    = 120.0f;
static const uint32_t FLY_MS     = 8000;     // longest a jump pad flight is followed
static const uint32_t FLY_SAMPLE_MS = 150;
static const uint32_t FLY_SETTLE_MS = 400;   // flight time before a steady height counts as landed
static const uint32_t FLY_LOST_MS = 500;     // no steps for this long during a flight counts as landed
static const float FLY_STEADY    = 10.0f;
static const float FLY_RISE      = 350.0f;   // height over the floor beside a pad that shows a launch, above a plain jump
static const float FLY_WENT      = 300.0f;   // a flight that ends closer than this and never rose this high went nowhere
static const float WJ_HEIGHT     = 120.0f;   // how close in height a wall jump must end to count
static const float WJ_TAKEOFF    = 70.0f;    // how close to its take-off a wall jump starts
static const float WJ_TAKEOFF_HEIGHT = 100.0f;
static const uint32_t WJ_JUDGE_MS = 4000;    // an attempt older than this no longer counts against the jump
static const uint32_t PAD_SKIP_CHANCE = 15;  // percent of routes that pass up a jump pad they could take
static const float PAD_SKIP_WEIGHT = 4.0f;   // how much more a launch counts on those routes
static const float FACE_NEAR     = 20.0f;    // closer than this across, the way to a waypoint is noise and the heading stays
static const uint32_t NEAR_MS    = 800;      // this long within reach of a waypoint ends any fast run, three times as long counts as reached
static const uint32_t HOVER_MS   = 1200;     // this long over or under a waypoint without getting closer in height gives up on it
static const float HOVER_CLOSE   = 40.0f;    // height change that counts as still moving
static const float GOAL_NEAR     = 60.0f;    // this close to the goal itself counts as there
static const float GOAL_NEAR_HEIGHT = 100.0f; // within this height of it
static const uint32_t SPIN_MS    = 2000;     // length of the turning check
static const float SPIN_TURN     = 12.5f;    // radians turned within it that count as turning on the spot, about two full turns
static const float SPIN_MOVE     = 100.0f;   // while staying this close to where it started
static const uint32_t SPIN_GAP_MS = 300;     // a longer break from moving along the path starts the check over
static const float SPIN_STUCK_MOVE = 60.0f;  // staying this close over the whole check counts as stuck
static const uint32_t SPIN_HOLD_MS = 800;    // fast turning only counts once it has stayed put this long
static const float SPIN_STUCK_TURN = 4.7f;   // once it has turned this much, about three quarters of a turn
static const float SPIN_NEAR_GOAL = 250.0f;  // turning on the spot this close to the goal counts as there, without stopping
static const float SPIN_NEAR_WAYPOINT = 160.0f; // and this close to a waypoint on the way moves on past it

static float Horizontal(const Vec3& a, const Vec3& b)
{
    return sqrtf((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z));
}

static void Face(NavSteer& s, const Vec3& from, const Vec3& to)
{
    float dx = to.x - from.x, dz = to.z - from.z;
    float len = sqrtf(dx * dx + dz * dz);
    if (len > 1.0f) { s.dir[0] = dx / len; s.dir[2] = dz / len; }
}

static bool Elapsed(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

static int g_searches;
void NavBeginFrame(int searches) { g_searches = searches; }

void NavWallJumped(BotNavState& st, uint32_t now) { st.wjAt = now ? now : 1; }

// A straight walk between two foot positions passes no map collision at the body's middle or shoulders
static bool Clear(const Vec3& a, const Vec3& b)
{
    const Sight* sight = MapSightGet();
    if (!sight) return true;
    float dx = b.x - a.x, dz = b.z - a.z;
    float len = sqrtf(dx * dx + dz * dz);
    if (len < 1.0f) return true;
    float sx = -dz / len * SHOULDER, sz = dx / len * SHOULDER;
    for (int k = -1; k <= 1; k++)
    {
        Vec3 p = { a.x + sx * k, a.y + BODY_HEIGHT, a.z + sz * k };
        Vec3 q = { b.x + sx * k, b.y + BODY_HEIGHT, b.z + sz * k };
        if (sight->Blocked(p, q)) return false;
    }
    return true;
}

bool NavClear(const Vec3& a, const Vec3& b) { return Clear(a, b); }

// Floor lies a short way under the spot reach along (x, z), so stepping there doesn't go off a ledge
static const float FOOTING_DEPTH = 400.0f;
static bool Footing(const Vec3& foot, float x, float z, float reach)
{
    const Sight* sight = MapSightGet();
    if (!sight) return true;
    Vec3 a = { foot.x + x * reach, foot.y + 50.0f, foot.z + z * reach };
    Vec3 b = { a.x, foot.y - FOOTING_DEPTH, a.z };
    return sight->Blocked(a, b);
}

// A jump, fall or jump pad lies just ahead: the bot faces along the path into it, running when it has far to go
static const float LEAP_REACH    = 700.0f;   // how close to a take-off or pad the bot lines up for it
static const float LEAP_RUN_GAP  = 450.0f;   // jumps longer than this need a run up
static const float PAD_RUN_GAP   = 600.0f;   // pads that throw the bot further than this along the floor
static void Leap(const BotNavState& st, const NavMesh* mesh, const Vec3& foot, NavSteer& s)
{
    for (size_t k = st.next; k < st.path.size() && k <= st.next + 1; k++)
    {
        const NavPoint& p = st.path[k];
        if (k == 0 || (p.type != NAV_JUMP && p.type != NAV_FALL && p.type != NAV_PAD)) continue;
        const NavPoint& from = st.path[k - 1];
        bool pad = p.type == NAV_PAD && p.pad >= 0 && p.pad < mesh->PadCount();
        if (p.type == NAV_PAD && !pad) continue;
        Vec3 at = pad ? mesh->Pad(p.pad).box.center : from.pos;
        if (k > st.next && Horizontal(foot, at) > LEAP_REACH) continue;
        if (pad && Horizontal(foot, at) > LEAP_REACH) continue;
        s.leap = true;
        if (pad) s.leapRun = Horizontal(at, p.pos) > PAD_RUN_GAP;
        else s.leapRun = p.type == NAV_JUMP && Horizontal(from.pos, p.pos) > LEAP_RUN_GAP;
        return;
    }
}

// How far the path runs on from the bot nearly straight along dir and clear of walls,
// so a fast run ends before a bend instead of carrying the bot into the corner
static float Room(BotNavState& st, const Vec3& foot, const Vec3& goalFoot, bool target, const float* dir, uint32_t now)
{
    if (st.roomAt && !Elapsed(now, st.roomAt) && st.roomNext == st.next)
    {
        float left = st.room - Horizontal(foot, st.roomPos);
        return left > 0.0f ? left : 0.0f;
    }
    float room = 0.0f;
    Vec3 from = foot;
    size_t k = st.next;
    Vec3 to = target ? goalFoot : st.path[k].pos;
    for (int seg = 0; seg < 4; seg++)
    {
        if (!target && st.path[k].type != NAV_WALK) break;
        float dx = to.x - from.x, dz = to.z - from.z;
        float len = sqrtf(dx * dx + dz * dz);
        if (len >= 1.0f)
        {
            if ((dx * dir[0] + dz * dir[2]) / len < RUN_BEND || !Clear(from, to)) break;
            room += len;
        }
        if (room >= RUN_LOOK || target || k + 1 >= st.path.size()) break;
        from = to;
        k++;
        target = st.complete && k + 1 >= st.path.size() && Clear(from, goalFoot);
        to = target ? goalFoot : st.path[k].pos;
    }
    st.room = room;
    st.roomPos = foot;
    st.roomAt = now + ROOM_MS;
    st.roomNext = st.next;
    return room;
}

// An open direction to step into, nearest the way the bot wants to go but not straight on,
// since straight on is what holds it up
static bool FindEscape(BotNavState& st, const Vec3& foot, const float* want)
{
    const Sight* sight = MapSightGet();
    if (!sight) return false;
    float best = -10.0f, bx = 0, bz = 0;
    Vec3 from = { foot.x, foot.y + BODY_HEIGHT, foot.z };
    for (int k = 0; k < 8; k++)
    {
        float a = k * 0.7853982f;
        float x = cosf(a), z = sinf(a);
        float dot = x * want[0] + z * want[2];
        if (dot > 0.9f) continue;
        float side = (x * want[2] - z * want[0]) * (float)st.escapeSide;
        float score = dot + (side > 0.0f ? 0.25f : 0.0f);
        if (score <= best) continue;
        Vec3 to = { foot.x + x * PROBE_REACH, from.y, foot.z + z * PROBE_REACH };
        if (sight->Blocked(from, to) || !Footing(foot, x, z, PROBE_REACH)) continue;
        best = score;
        bx = x;
        bz = z;
    }
    st.escapeSide = -st.escapeSide;
    if (best < -5.0f) return false;
    st.escapeDir[0] = bx;
    st.escapeDir[1] = bz;
    return true;
}

// Left or right of the way the bot wants to go, whichever is open, else back out
static void PickSide(BotNavState& st, const Vec3& foot, const float* want)
{
    float sx = -want[2] * (float)st.sideFlip, sz = want[0] * (float)st.sideFlip;
    st.sideFlip = -st.sideFlip;
    float tries[4][2] = { { sx, sz }, { -sx, -sz }, { (sx - want[0]) * 0.7071f, (sz - want[2]) * 0.7071f },
                          { (-sx - want[0]) * 0.7071f, (-sz - want[2]) * 0.7071f } };
    for (int k = 0; k < 4; k++)
    {
        Vec3 to = { foot.x + tries[k][0] * SIDE_REACH, foot.y, foot.z + tries[k][1] * SIDE_REACH };
        if (!Clear(foot, to) || !Footing(foot, tries[k][0], tries[k][1], SIDE_REACH * 2.0f)) continue;
        st.sideDir[0] = tries[k][0];
        st.sideDir[1] = tries[k][1];
        return;
    }
    bool back = Footing(foot, -want[0], -want[2], SIDE_REACH * 2.0f);
    st.sideDir[0] = back ? -want[0] : 0.0f;
    st.sideDir[1] = back ? -want[2] : 0.0f;
}

// Map-death spots (wire, pit): avoid nearby edges for a while so bots don't repeat them
struct DangerSpot { Vec3 pos; uint32_t until; };
static const int MAX_DANGER = 32;
static const uint32_t DANGER_MS = 60000;
static DangerSpot g_danger[MAX_DANGER];
static int g_dangerNext;

void NavNoteDanger(const Vec3& pos, uint32_t now)
{
    g_danger[g_dangerNext++ % MAX_DANGER] = { pos, now + DANGER_MS };
}

// Stretches bots keep getting held up on, shared by all bots on the current map
struct SharedEdge { uint64_t key; int fails; uint32_t lastFail, until; };
static std::vector<SharedEdge> g_shared;
static const NavMesh* g_sharedMesh;
static const int SHARED_FAILS = 3;              // give ups on a stretch, by any bots, before all bots leave it out
static const uint32_t SHARED_FAIL_MS = 60000;   // each within this long of the one before
static const uint32_t SHARED_MS = 180000;       // how long all bots leave it out

static void SharedFor(const NavMesh* mesh)
{
    if (mesh == g_sharedMesh) return;
    g_shared.clear();
    g_sharedMesh = mesh;
}

static bool SharedOut(const SharedEdge& e, uint32_t now) { return e.until && !Elapsed(now, e.until); }

void NavForgetFailures()
{
    g_shared.clear();
}

static void MakePath(BotNavState& st, const NavMesh* mesh, const Vec3& foot, const Vec3& goalFoot, uint32_t now)
{
    st.repathDue = false;
    st.path.clear();
    st.next = 0;
    st.jumped = false;
    st.pathAt = now;
    std::vector<uint64_t> avoid = st.avoid;
    for (const SharedEdge& e : g_shared)
        if (SharedOut(e, now)) avoid.push_back(e.key);
    // Avoid a few edges around map-death spots; keep the list short for FindPath
    int dangerEdges = 0;
    for (const DangerSpot& d : g_danger)
    {
        if (!d.until || Elapsed(now, d.until) || dangerEdges >= 16) continue;
        int node = mesh->Nearest(d.pos);
        if (node < 0) continue;
        int c;
        const NavEdge* e = mesh->EdgesOf(node, c);
        for (int k = 0; k < c && dangerEdges < 16; k++, dangerEdges++)
            avoid.push_back(((uint64_t)(uint32_t)node << 32) | (uint32_t)e[k].to);
    }
    // Now and then a route passes up a jump pad it could take, unless the pad is the only way on
    uint32_t roll = (now ^ (uint32_t)(uintptr_t)&st) * 2654435761u;
    float padWeight = (roll >> 16) % 100 < PAD_SKIP_CHANCE ? PAD_SKIP_WEIGHT : NAV_PAD_WEIGHT;
    // Per-bot route bias for the whole match: spreads bots out without repath hesitation
    uint32_t variety = (uint32_t)(uintptr_t)&st * 2654435761u;
    if (!mesh->FindPath(foot, goalFoot, st.path, &st.goalNode, &avoid, &st.complete, MapSightGet(), st.team, st.wallJumps,
                        padWeight, variety))
    {
        st.path.clear();
        st.checkAt = now + FAIL_RETRY_MS;
        return;
    }
    // Skip the start node when the bot is on it or can walk straight on to the next one
    if (st.path.size() > 1 && (Horizontal(foot, st.path[0].pos) < TIGHT_RADIUS || Clear(foot, st.path[1].pos))) st.next = 1;
}

// Leaves the edge into the current waypoint out of paths for a while, true when that now holds for every bot.
// Climbs onto destructible objects can take a few tries, so those are only ever left out by the bot itself.
static bool Avoid(BotNavState& st, const NavMesh* mesh, uint32_t now)
{
    if (st.next == 0 || st.next >= st.path.size()) return false;
    uint64_t key = ((uint64_t)(uint32_t)st.path[st.next - 1].node << 32) | (uint32_t)st.path[st.next].node;
    if (st.avoid.size() >= 16) st.avoid.erase(st.avoid.begin());
    st.avoid.push_back(key);
    st.avoidUntil = now + AVOID_MS;
    int to = st.path[st.next].node;
    if (to >= 0 && to < mesh->NodeCount() && mesh->BlastOf(to) >= 0) return false;
    for (SharedEdge& e : g_shared)
    {
        if (e.key != key) continue;
        if (now - e.lastFail > SHARED_FAIL_MS) e.fails = 0;
        e.fails++;
        e.lastFail = now;
        if (e.fails < SHARED_FAILS || SharedOut(e, now)) return false;
        e.until = now + SHARED_MS;
        if (!e.until) e.until = 1;
        return true;
    }
    if (g_shared.size() >= 64) g_shared.erase(g_shared.begin());
    g_shared.push_back({ key, 1, now, 0 });
    return false;
}

// A destructible object sits on the next stretch of the path close to the bot, returns that waypoint
static const NavPoint* BreakAhead(const BotNavState& st, const Vec3& foot)
{
    for (size_t i = st.next; i < st.path.size() && i <= st.next + 1; i++)
        if (st.path[i].type == NAV_BREAK && Horizontal(foot, st.path[i].pos) < BREAK_REACH) return &st.path[i];
    return 0;
}

static NavSteer Step(BotNavState& st, const NavMesh* mesh, const Vec3& pos, const Vec3& goal, uint32_t now)
{
    NavSteer s;
    Face(s, pos, goal);
    if (!mesh || mesh->NodeCount() == 0) return s;
    SharedFor(mesh);

    Vec3 foot = { pos.x, pos.y - FOOT_OFFSET, pos.z };
    Vec3 goalFoot = { goal.x, goal.y - FOOT_OFFSET, goal.z };
    if (!st.avoid.empty() && Elapsed(now, st.avoidUntil)) st.avoid.clear();
    uint32_t gap = now - st.lastStep;

    // In the air off a jump pad: steer toward where the launch comes down, nothing counts as being stuck
    if (st.flyAt)
    {
        bool down = gap > FLY_LOST_MS || now - st.flyAt > FLY_MS;
        if (!down && now - st.flySample >= FLY_SAMPLE_MS)
        {
            down = now - st.flyAt > FLY_SETTLE_MS && fabsf(foot.y - st.flyY) < FLY_STEADY;
            st.flySample = now;
            st.flyY = foot.y;
        }
        if (foot.y > st.flyTop) st.flyTop = foot.y;
        st.lastStep = now;
        st.stuckCount = 0;
        st.stuckPos = foot;
        st.stuckAt = now + STUCK_MS;
        st.quickAt = 0;
        st.still = false;
        st.slipPos = foot;
        st.slipWalk = 0;
        if (!down)
        {
            s.flying = true;
            s.onPath = true;
            // Thrown by a pad off its path: goes with the throw, pulling back drops the bot short
            if (st.flyPad >= 0 && (st.flyDir[0] != 0.0f || st.flyDir[1] != 0.0f))
            {
                s.dir[0] = st.flyDir[0];
                s.dir[2] = st.flyDir[1];
            }
            else if (st.next < st.path.size()) Face(s, foot, st.path[st.next].pos);
            return s;
        }
        st.flyAt = 0;
        st.flyPad = -1;
        s.landed = true;
        // Came down about where it started: the pad didn't launch, leave that launch out for a while
        if (Horizontal(foot, st.flyFrom) < FLY_WENT && st.flyTop - st.flyFrom.y < FLY_WENT &&
            st.next < st.path.size() && st.path[st.next].type == NAV_PAD)
            s.leftOut = Avoid(st, mesh, now);
        st.repathDue = true;
    }

    // Stepped onto a jump pad the path doesn't run over: rides the launch out wherever it goes
    int pad = NavPadAt(mesh, foot);
    if (pad >= 0)
    {
        bool planned = false;
        for (size_t i = st.next; i < st.path.size() && i <= st.next + 1; i++)
            if (st.path[i].type == NAV_PAD && st.path[i].pad == pad && i > 0) planned = true;
        if (!planned)
        {
            const NavPad& np = mesh->Pad(pad);
            float hx = np.vel.x, hz = np.vel.z;
            float len = sqrtf(hx * hx + hz * hz);
            st.flyPad = pad;
            st.flyDir[0] = !np.steer && len > 100.0f ? hx / len : 0.0f;
            st.flyDir[1] = !np.steer && len > 100.0f ? hz / len : 0.0f;
            st.flyAt = now ? now : 1;
            st.flySample = now;
            st.flyY = foot.y;
            st.flyTop = foot.y;
            st.flyFrom = foot;
            st.lastStep = now;
            st.repathDue = true;
            s.launched = true;
            s.flying = true;
            s.onPath = true;
            if (st.flyDir[0] != 0.0f || st.flyDir[1] != 0.0f) { s.dir[0] = st.flyDir[0]; s.dir[2] = st.flyDir[1]; }
            else if (st.next < st.path.size()) Face(s, foot, st.path[st.next].pos);
            return s;
        }
    }

    // Back after a while of fighting or standing: the time away doesn't count as being stuck,
    // unless the bot was hitting what blocks its way
    if (now - st.lastStep > 200 && !st.attacked)
    {
        st.stuckCount = 0;
        st.stuckPos = foot;
        st.stuckAt = now + STUCK_MS;
        st.quickAt = 0;
        st.escapeUntil = 0;
        st.nearAt = 0;
        st.hoverAt = 0;
    }

    bool check = Elapsed(now, st.stuckAt);
    if (check)
    {
        bool lastWp = st.next + 1 >= st.path.size();
        bool still = !st.path.empty() && st.next < st.path.size() && Horizontal(foot, st.stuckPos) < STUCK_MOVE &&
                     Horizontal(foot, st.path[st.next].pos) >= (lastWp ? ARRIVE_RADIUS : TIGHT_RADIUS);
        st.stuckCount = still ? st.stuckCount + 1 : 0;
        st.stuckPos = foot;
        st.stuckAt = now + STUCK_MS;
    }

    // Running in place for a moment, only measured while the bot is being moved
    if (now - st.lastStep > 200) st.still = false;
    st.lastStep = now;
    if (!st.walking || st.quickAt == 0) { st.quickPos = foot; st.quickAt = now + QUICK_MS; }
    else if (Elapsed(now, st.quickAt))
    {
        st.still = Horizontal(foot, st.quickPos) < QUICK_MOVE;
        st.quickPos = foot;
        st.quickAt = now + QUICK_MS;
    }

    // Barely moved over a couple of seconds of walking, even when each short check saw a little
    // movement, such as wedged under stairs or a slope and bouncing off it
    bool slipped = false;
    if (gap > SLIP_GAP_MS) { st.slipPos = foot; st.slipWalk = 0; st.sideTries = 0; }
    else if (st.walking) st.slipWalk += gap < 200 ? gap : 200;
    if (st.slipWalk >= SLIP_MS)
    {
        slipped = Horizontal(foot, st.slipPos) < SLIP_MOVE && Horizontal(foot, goalFoot) > ARRIVE_RADIUS * 2.0f;
        st.sideTries = slipped ? st.sideTries + 1 : 0;
        st.slipPos = foot;
        st.slipWalk = 0;
    }

    // Blocked on a destructible object along the path: hit it until it breaks, or go around after a while
    bool breaking = false, repath = false;
    bool blocked = st.stuckCount > 0 || st.still;
    const NavPoint* blast = blocked ? BreakAhead(st, foot) : 0;
    if (blast)
    {
        if (!st.breakSince) st.breakSince = now;
        if (Elapsed(now, st.breakSince + BREAK_GIVE_UP_MS)) { s.leftOut = Avoid(st, mesh, now); st.breakSince = 0; repath = true; }
        else { breaking = true; s.aim = blast->pos; }
    }
    else if (!blocked) st.breakSince = 0;

    // Blocked anywhere else: jump, then hit, then leave that stretch out of the path
    if (!breaking && check && st.stuckCount >= 3)
    {
        s.leftOut = Avoid(st, mesh, now);
        st.stuckCount = 0;
        st.escapes = 0;
        st.escapeUntil = 0;
        s.gaveUp = true;
        repath = true;
    }

    // A breakable object the path runs onto was destroyed
    for (size_t i = st.next; i < st.path.size() && i < st.next + 3; i++)
    {
        int n = st.path[i].node;
        if (n >= 0 && n < mesh->NodeCount() && mesh->Down(n)) { repath = true; break; }
    }

    if (repath) st.repathDue = true;
    // A goal that jumped somewhere else, like the next roaming stretch, is routed right away rather than
    // walking on along the old way for a moment
    if (!st.path.empty() && (Horizontal(goalFoot, st.goalPos) > GOAL_SWITCH || fabsf(goalFoot.y - st.goalPos.y) > GOAL_SWITCH))
        st.repathDue = true;
    if (st.repathDue || st.checkAt == 0 || Elapsed(now, st.checkAt))
    {
        st.checkAt = now + CHECK_MS;
        // Goals are only routed again once they moved a fair way, goals off the navmesh even further,
        // every new route can search most of the map
        float far = st.complete ? GOAL_MOVE : UNREACHABLE_MOVE;
        bool moved = (Horizontal(goalFoot, st.goalPos) > far || fabsf(goalFoot.y - st.goalPos.y) > far) &&
                     mesh->NearestOpen(goalFoot, MapSightGet()) != st.goalNode;
        if (st.path.empty() || st.repathDue || (!breaking && (moved || Elapsed(now, st.pathAt + REPATH_MS))))
        {
            if (g_searches > 0)
            {
                g_searches--;
                MakePath(st, mesh, foot, goalFoot, now);
                st.goalPos = goalFoot;
            }
            else
            {
                // Out of searches this frame, try again on the next one
                st.repathDue = true;
                st.checkAt = now;
            }
        }
    }
    if (st.path.empty()) return s;

    // Waypoint far above with no climb edge: repath instead of running at the wall
    if (st.next < st.path.size())
    {
        const NavPoint& np = st.path[st.next];
        if (np.pos.y - foot.y > 300.0f && np.type != NAV_JUMP && np.type != NAV_PAD && np.type != NAV_WALLJUMP)
        {
            if (st.next > 0 && st.avoid.size() < 16)
                st.avoid.push_back(((uint64_t)(uint32_t)st.path[st.next - 1].node << 32) | (uint32_t)np.node);
            st.path.clear();
            st.repathDue = true;
            return s;
        }
    }

    // Launched by the jump pad the path runs over: on the pad, or already well above the floor beside it
    for (size_t i = st.next; i < st.path.size() && i <= st.next + 1; i++)
    {
        const NavPoint& p = st.path[i];
        if (p.type != NAV_PAD || p.pad < 0 || p.pad >= mesh->PadCount() || i == 0) continue;
        const NavBox& box = mesh->Pad(p.pad).box;
        Vec3 probe = { foot.x, foot.y + 20.0f, foot.z };
        bool on = box.Inside(probe, 30.0f);
        bool rose = foot.y - st.path[i - 1].pos.y > FLY_RISE && Horizontal(foot, box.center) < Horizontal(st.path[i - 1].pos, box.center) + 300.0f;
        if (!on && !rose) continue;
        st.next = i;
        st.flyAt = now ? now : 1;
        st.flySample = now;
        st.flyY = foot.y;
        st.flyTop = foot.y;
        st.flyFrom = foot;
        s.launched = true;
        s.flying = true;
        s.onPath = true;
        Face(s, foot, p.pos);
        return s;
    }

    const NavPoint* wp = &st.path[st.next];
    bool last = st.next + 1 >= st.path.size();
    bool inHeight = wp->type == NAV_WALK || wp->type == NAV_BREAK ||
                    fabsf(foot.y - wp->pos.y) < (wp->type == NAV_WALLJUMP ? WJ_HEIGHT : ARRIVE_HEIGHT);
    float wpDist = Horizontal(foot, wp->pos);
    // Circling close to a waypoint it must walk right up to, such as after a fast run: counts as reached after a moment
    if (wpDist < ARRIVE_RADIUS && inHeight)
    {
        if (!st.nearAt || st.nearNext != st.next) { st.nearAt = now ? now : 1; st.nearNext = st.next; }
    }
    else st.nearAt = 0;
    bool lingered = st.nearAt && now - st.nearAt > NEAR_MS;
    // Right over or under a waypoint out of height without getting any closer, such as standing on a ramp
    // above a fall's landing: that stretch is left out and the path made anew
    if (wpDist < ARRIVE_RADIUS && !inHeight && st.next > 0)
    {
        // Rising or falling, such as mid-jump, keeps the timer from running
        float gapY = fabsf(foot.y - wp->pos.y);
        if (!st.hoverAt || st.hoverNext != st.next || fabsf(gapY - st.hoverGap) > HOVER_CLOSE)
        {
            st.hoverAt = now ? now : 1;
            st.hoverNext = st.next;
            st.hoverGap = gapY;
        }
        else if (now - st.hoverAt > HOVER_MS)
        {
            s.leftOut = Avoid(st, mesh, now);
            s.gaveUp = true;
            st.hoverAt = 0;
            st.repathDue = true;
        }
    }
    else st.hoverAt = 0;
    // Near a waypoint the bot heads on to the next one only along a clear line, so it doesn't
    // cut into door frames and wall ends; otherwise it walks right up to this one first
    // Lingering a long while still moves on, so a waypoint it can't quite touch doesn't hold it forever.
    // Standing on the goal itself counts as there even when the last waypoint sits a little off it.
    bool lingeredLong = st.nearAt && now - st.nearAt > NEAR_MS * 3;
    bool onGoal = last && Horizontal(foot, goalFoot) < GOAL_NEAR && fabsf(foot.y - goalFoot.y) < GOAL_NEAR_HEIGHT;
    if (onGoal || (wpDist < ARRIVE_RADIUS && inHeight &&
        (last || wpDist < TIGHT_RADIUS || lingeredLong || Clear(foot, st.path[st.next + 1].pos))))
    {
        if (last)
        {
            s.onPath = true;
            s.atGoal = true;
            // The goal is out of reach from here, such as on top of an object: hit what's under it and try jumping up.
            // A goal across a gap is left alone so the bot doesn't lunge or jump off the edge at it.
            if ((!st.complete && Horizontal(foot, goalFoot) < UNDER_REACH) || (st.complete && goalFoot.y - foot.y > REACH_HEIGHT))
            {
                s.attack = true;
                s.breaking = true;
                s.aim = goal;
                if (Elapsed(now, st.jumpAt)) { s.jump = true; st.jumpAt = now + JUMP_COOLDOWN_MS; }
            }
            return s;
        }
        st.next++;
        st.jumped = false;
        st.escapes = 0;
        st.wjAt = 0;
        st.nearAt = 0;
        st.hoverAt = 0;
        wp = &st.path[st.next];
    }

    // A wall jump up to this waypoint: walk to its take-off, then ask for the jump at the wall.
    // Still below after trying means it fell short; after two misses that jump is left out for a while.
    if (wp->type == NAV_WALLJUMP && st.next > 0 && foot.y < wp->pos.y - WJ_HEIGHT)
    {
        const NavPoint& from = st.path[st.next - 1];
        uint64_t key = ((uint64_t)(uint32_t)from.node << 32) | (uint32_t)wp->node;
        if (st.wjAt)
        {
            if (st.wjTry == key && now - st.wjAt < WJ_JUDGE_MS)
            {
                if (st.wjKey == key) st.wjFails++;
                else { st.wjKey = key; st.wjFails = 1; }
                if (st.wjFails >= 2)
                {
                    s.leftOut = Avoid(st, mesh, now);
                    st.wjFails = 0;
                }
                st.repathDue = true;
            }
            st.wjAt = 0;
        }
        s.onPath = true;
        if (st.repathDue || Horizontal(foot, from.pos) > WJ_TAKEOFF || fabsf(foot.y - from.pos.y) > WJ_TAKEOFF_HEIGHT)
        {
            Face(s, foot, from.pos);
            return s;
        }
        WallJumpDir(wp->pad, s.dir[0], s.dir[2]);
        s.wallJump = true;
        s.land = wp->pos;
        st.wjTry = key;
        return s;
    }

    s.onPath = true;
    // On the last stretch it heads straight for the goal only when the path reaches it and no wall stands
    // in between, otherwise it walks round by the waypoint first. A launch waits for its pad, so it walks onto that.
    bool padNext = wp->type == NAV_PAD && wp->pad >= 0 && wp->pad < mesh->PadCount();
    bool target = !padNext && st.complete && st.next + 1 >= st.path.size() && Clear(foot, goalFoot);
    Vec3 to = padNext ? mesh->Pad(wp->pad).box.center : target ? goalFoot : wp->pos;
    if (Horizontal(foot, to) < FACE_NEAR && (st.heading[0] != 0.0f || st.heading[1] != 0.0f))
    {
        s.dir[0] = st.heading[0];
        s.dir[2] = st.heading[1];
    }
    else Face(s, foot, to);

    // Turned round and round on one spot: right by the goal it counts as there, circling a waypoint moves on past it,
    // otherwise it walks away from the spot and routes anew
    if (st.spinDue)
    {
        st.spinDue = false;
        bool spinNear = st.spinNear;
        st.spinNear = false;
        if (st.next + 1 >= st.path.size() && Horizontal(foot, goalFoot) < SPIN_NEAR_GOAL)
        {
            s.atGoal = true;
            return s;
        }
        if (st.next + 1 < st.path.size() && Horizontal(foot, wp->pos) < SPIN_NEAR_WAYPOINT && wp->type == NAV_WALK)
        {
            st.next++;
            st.nearAt = 0;
            st.hoverAt = 0;
            wp = &st.path[st.next];
            Face(s, foot, wp->pos);
        }
        // Circled the goal it had until a moment ago, the way to the new one is already made
        else if (spinNear) {}
        else
        {
            s.spun = true;
            PickSide(st, foot, s.dir);
            st.sideUntil = now + SIDE_MS;
            st.escapeUntil = 0;
            st.stuckCount = 0;
            st.repathDue = true;
        }
    }

    // Held up against a wall: step aside into open space for a moment, and after a few tries
    // leave that stretch out of the path. Only hits ahead when no way around is open.
    bool escaping = !breaking && st.escapeUntil && !Elapsed(now, st.escapeUntil);
    if (!breaking && !escaping && check && st.stuckCount >= 2)
    {
        if (FindEscape(st, foot, s.dir))
        {
            escaping = true;
            s.escaped = true;
            st.escapeUntil = now + ESCAPE_MS;
            // Held up around the same spot again and again, even with the path made anew: route around it
            if (st.spotEscapes > 0 && Horizontal(foot, st.escapeSpot) < SPOT_RADIUS && now - st.spotAt < SPOT_MS)
                st.spotEscapes++;
            else
            {
                st.escapeSpot = foot;
                st.spotEscapes = 1;
            }
            st.spotAt = now;
            if (++st.escapes >= 3 || st.spotEscapes >= 3)
            {
                s.leftOut = Avoid(st, mesh, now);
                st.escapes = 0;
                st.spotEscapes = 0;
                st.repathDue = true;
                s.gaveUp = true;
            }
        }
    }
    if (!escaping) st.escapeUntil = 0;

    // Walks sideways out of a spot it barely moved from, and routes around it when that happens again
    bool siding = !breaking && st.sideUntil && !Elapsed(now, st.sideUntil);
    if (!breaking && slipped && !siding)
    {
        PickSide(st, foot, s.dir);
        siding = true;
        s.sidestep = true;
        st.sideUntil = now + SIDE_MS;
        if (st.sideTries >= 2)
        {
            s.leftOut = Avoid(st, mesh, now);
            s.gaveUp = true;
            st.sideTries = 0;
        }
        st.repathDue = true;
    }
    if (!siding) st.sideUntil = 0;
    else
    {
        escaping = false;
        st.escapeUntil = 0;
    }

    if (breaking) { s.attack = true; s.breaking = true; }
    else if (siding)
    {
        s.dir[0] = st.sideDir[0];
        s.dir[2] = st.sideDir[1];
    }
    else if (escaping)
    {
        s.dir[0] = st.escapeDir[0];
        s.dir[2] = st.escapeDir[1];
    }
    else if (st.stuckCount >= 2)
    {
        s.attack = true;
        s.aim = { foot.x + s.dir[0] * AIM_AHEAD, pos.y, foot.z + s.dir[2] * AIM_AHEAD };
    }
    if (!siding && wp->type == NAV_JUMP && !st.jumped && Elapsed(now, st.jumpAt))
    {
        s.jump = true;
        st.jumped = true;
        st.jumpAt = now + JUMP_COOLDOWN_MS;
    }
    // Running in place against a lip or corner: jump to get over or free
    if (!breaking && !siding && (st.still || st.stuckCount > 0) && Elapsed(now, st.jumpAt))
    {
        s.jump = true;
        st.jumpAt = now + JUMP_COOLDOWN_MS;
    }
    if (!breaking && !escaping && !siding && !s.attack) Leap(st, mesh, foot, s);
    if (!breaking && !escaping && !siding && !s.jump && st.stuckCount == 0 && !st.still) s.room = Room(st, foot, goalFoot, target, s.dir, now);
    else st.roomAt = 0;
    // Circling a waypoint: no fast run, so it can slow down and step onto it
    if (lingered) s.room = 0.0f;
    return s;
}

NavSteer NavStep(BotNavState& st, const NavMesh* mesh, const Vec3& pos, const Vec3& goal, uint32_t now, int team)
{
    st.team = team;
    NavSteer s = Step(st, mesh, pos, goal, now);
    st.attacked = s.attack;
    if (s.dir[0] != 0.0f || s.dir[2] != 0.0f) { st.heading[0] = s.dir[0]; st.heading[1] = s.dir[2]; }
    return s;
}

bool NavMoved(BotNavState& st, const float* dir, const Vec3& pos, uint32_t now)
{
    float len = sqrtf(dir[0] * dir[0] + dir[2] * dir[2]);
    if (!(len >= 0.01f)) return false;
    float x = dir[0] / len, z = dir[2] / len;
    bool restart = !st.spinLast || now - st.spinLast > SPIN_GAP_MS || Horizontal(pos, st.spinPos) > SPIN_MOVE;
    bool stuck = false;
    if (!restart && now - st.spinAt > SPIN_MS)
    {
        // Slower turning still counts when it got practically nowhere the whole time
        stuck = Horizontal(pos, st.spinPos) < SPIN_STUCK_MOVE && st.spinTurn >= SPIN_STUCK_TURN;
        restart = !stuck;
    }
    if (restart)
    {
        st.spinAt = now;
        st.spinPos = pos;
        st.spinTurn = 0.0f;
    }
    else
    {
        float dot = x * st.spinDir[0] + z * st.spinDir[1];
        st.spinTurn += acosf(dot > 1.0f ? 1.0f : dot < -1.0f ? -1.0f : dot);
    }
    st.spinDir[0] = x;
    st.spinDir[1] = z;
    st.spinLast = now ? now : 1;
    if (!stuck && (st.spinTurn < SPIN_TURN || now - st.spinAt < SPIN_HOLD_MS)) return false;
    st.spinAt = now;
    st.spinPos = pos;
    st.spinTurn = 0.0f;
    st.spinDue = true;
    st.spinNear = false;
    // Circling right by the goal or a waypoint on the way is settled on the next step without stopping
    if (st.next < st.path.size())
    {
        bool last = st.next + 1 >= st.path.size();
        const NavPoint& wp = st.path[st.next];
        st.spinNear = last ? Horizontal(pos, st.goalPos) < SPIN_NEAR_GOAL
                           : Horizontal(pos, wp.pos) < SPIN_NEAR_WAYPOINT && wp.type == NAV_WALK;
    }
    return !st.spinNear;
}

int NavPadAt(const NavMesh* mesh, const Vec3& pos)
{
    if (!mesh) return -1;
    Vec3 probe = { pos.x, pos.y - FOOT_OFFSET + 20.0f, pos.z };
    for (int i = 0; i < mesh->PadCount(); i++)
        if (mesh->Pad(i).box.Inside(probe, 30.0f)) return i;
    return -1;
}
