// BotMatch: bots in the room roster get an actor each, driven by this client.
#include <windows.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <float.h>
#include <math.h>
#include "S4PluginAPI.h"
#include "MapNav.h"
#include "BotNav.h"
#include "BotBrain.h"
#include "BotShared.h"

#pragma comment(lib, "user32.lib")

const S4PluginApi* api;

static const uintptr_t ADDR_SET_TEAM        = 0x4BB970;
const uintptr_t ADDR_ACTOR_MGR_PTR   = 0x10E1908;
static const uintptr_t OFF_ACTOR_POS        = 0x294;
static const uintptr_t OFF_ACTOR_TEAM       = 0x4C;
static const uint32_t  ITEM_SWORD           = 2000001;



bool GetPos(void* actor, float* out)
{
    if (!api->ReadMemory((char*)actor + OFF_ACTOR_POS, out, 12)) return false;
    return _finite(out[0]) && _finite(out[1]) && _finite(out[2]);
}

// Team objects the game keeps; the actor's team field points at one of them
int GetTeams(void** out, int cap)
{
    int n = 0;
    __try
    {
        char* mgr = *(char**)ADDR_ACTOR_MGR_PTR;
        char* c = mgr ? *(char**)(mgr + 4) : 0;
        if (!c) return 0;
        void** b = *(void***)(c + 4);
        void** e = *(void***)(c + 8);
        for (; b && b < e && n < cap; ++b) if (*b) out[n++] = *b;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

static void* WeaponContainer(void* actor)
{
    void* c = 0;
    api->ReadMemory((char*)actor + 0x240, &c, 4);
    return c;
}

// The actor's current action object is at +0x10 and its id at +0x10 of that
int ActionId(void* actor)
{
    char* act = 0;
    int id = -1;
    api->ReadMemory((char*)actor + 0x10, &act, 4);
    if (act) api->ReadMemory(act + 0x10, &id, 4);
    return id;
}

// Rebuilds the weapon attachments and puts the actor in action 3, as the remote player spawn does at its end
int RefreshWeapons(void* actor)
{
    __try { ((void (__fastcall*)(void*))0x458670)(actor); return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Switches the actor to the action with the given id
int SetActionById(void* actor, int id)
{
    __try
    {
        void* act = ((void* (__fastcall*)(void*, void*, int))0x434750)(actor, 0, id);
        if (!act) return 0;
        ((void (__fastcall*)(void*, void*, void*))0x4511F0)(actor, 0, act);
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}


// Bots wait as long as the local player takes from going down to respawning
DWORD g_respawnMs = RESPAWN_MS;

// Switches the actor's state right away, without the checks player actions go through
bool EnterState(void* actor, int id)
{
    __try
    {
        void* st = ((void* (__fastcall*)(void*, void*, int))0x434750)(actor, 0, id);
        if (!st) return false;
        ((void (__fastcall*)(void*, void*, void*))0x451140)(actor, 0, st);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return ActionId(actor) == id;
}

static uint32_t g_rng = 0x9E3779B9;
uint32_t Rand()
{
    g_rng = g_rng * 1664525u + 1013904223u + GetTickCount();
    return g_rng >> 8;
}




const uintptr_t ADDR_FIND_ACTOR_ID   = 0x4D9EB0;
const uintptr_t ADDR_ROOM_STATE_PTR  = 0x10E1568;
const uintptr_t OFF_ACTOR_ID_LO      = 0x40;
const uintptr_t OFF_ACTOR_ID_HI      = 0x44;

RosterBot g_roster[MAX_ROSTER];

// Touchdown ball (rule +0xB0): pos at +0x24, holder id at +0x10 (0 = free)
static const uintptr_t OFF_RULE = 0xB4;
static const uintptr_t OFF_RULE_BALL = 0xB0;
static const uintptr_t OFF_BALL_HOLDER = 0x10;
static const uintptr_t OFF_BALL_POS = 0x24;
static bool BallState(float* pos, uint64_t* holder)
{
    __try
    {
        char* state = *(char**)ADDR_ROOM_STATE_PTR;
        char* rule = state ? *(char**)(state + OFF_RULE) : 0;
        char* ball = rule ? *(char**)(rule + OFF_RULE_BALL) : 0;
        if (!ball) return false;
        float p[3];
        memcpy(p, ball + OFF_BALL_POS, sizeof(p));
        if (!(fabsf(p[0]) < 1e6f) || !(fabsf(p[1]) < 1e6f) || !(fabsf(p[2]) < 1e6f)) return false;
        if (pos) memcpy(pos, p, sizeof(p));
        if (holder) *holder = *(uint64_t*)(ball + OFF_BALL_HOLDER);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}



void StandStill(void* actor);








static int AddBot(void* actor);
bool g_halftime;
bool g_roundBreak;
static bool g_breakIn;
bool g_resultIn;
static DWORD g_roundBreakEnd;
bool OutOfPlay() { return g_halftime || g_roundBreak || g_breakIn; }
bool g_puppets;


void* g_bots[MAX_BOTS];
DWORD g_nextAttack[MAX_BOTS];
// Last good position and fall time, to break falling loops
static float g_lastGood[MAX_BOTS][3];
static DWORD g_fellAt[MAX_BOTS];
static bool  g_chaseMe;

BotNavState g_botNav[MAX_BOTS];
static const NavMesh* g_navMesh;


static const float ATTACK_RANGE = 180.0f;
static const float ATTACK_HEIGHT = 200.0f;
static const float BREAK_RUSH_RANGE = 700.0f;   // target this close: break objects in the way faster
static const DWORD ATTACK_MS = 900;
static const DWORD BREAK_MS = 650;
static const DWORD BREAK_RUSH_MS = 350;
static const int HEAVY_CHANCE = 80;
static const int RIGHT_CHANCE = 40;

// Swings that take several ticks of button input
// Fire: left button held for hold ms while aiming at target, released before 200 ms it is a tap
Swing g_swing[MAX_BOTS];

// Melee moves: a press or a short string of presses for one attack, with an optional follow-up once it ends
enum { MV_NONE, MV_TAP, MV_MASH, MV_HEAVY, MV_RTAP, MV_RHOLD, MV_SPIN, MV_JUMP, MV_GLUE };
enum { FU_NONE, FU_HEAVY, FU_HEAVY_OR_DASH, FU_HEAVY_MAYBE };
struct Melee
{
    int move, step, taps, done, then, style, active, lastState, startState;
    DWORD start, at, end, hold, cool, spAt, rollAt, sawAttackAt, activeUntil, distAt;
    void* target;
    void* activeFor;
    bool held1, held2, walk, jumpRelease, guard, seen;
    float aggro, flair, lastDist, closing;
};
static Melee g_melee[MAX_BOTS];

// Running, cover, dodging and repositioning
enum { PLAN_NONE, PLAN_FLEE, PLAN_RUSH, PLAN_RETREAT, PLAN_BURST, PLAN_BOMB, PLAN_REGROUP, PLAN_COVER };
struct Move
{
    DWORD runAskAt, runTryAt, jumpRunAt, periodEnd;
    DWORD runStartAt, roomLowAt;     // when the current run began, and since when too little way is left for it
    bool periodRun, periodHunt;
    int plan;
    DWORD planUntil, lowRollAt, retreatRollAt, wallRollAt, rageRollAt, crowdRollAt;
    DWORD counterAt, counterUntil;   // it strikes back in this window after dodging an attack
    uint32_t bombSeen;
    Vec3 goal;
    int sit;
    DWORD sitAt, sitCheckAt, sitCool;
    float sitFrom[3];
    DWORD hurtAt, hurtDodged, hurtReacted;
    bool hurtMelee;
    float hurtFrom[3], hurtDist;
    DWORD dodgeAt, gunReactAt, preAt;
    void* atkActor;
    int atkState;
    int jd, jdCmd;
    DWORD jdAt;
    float jdFace[3];
    int stunStep;
    DWORD stunAt, stunRollAt, stunRolledAt, stunHitAt;
    int wj;
    DWORD wjAt, wjDelay;
    float wjDir[3], wjFrom[3];
    bool wjNav;               // the wall jump is a path's, steering on toward wjLand after the kick
    float wjLand[3];
    bool wjPref;              // takes wall jumps along paths, rolled now and then
    DWORD wjPrefAt;
    DWORD strafeUntil;
    float strafeSide;
    const char* note;
    DWORD noteAt;
    int noteState;
    float noteSp;
    float spGone;
    DWORD spAt, spUsedAt;
    int spMode;
};
static Move g_move[MAX_BOTS];

// Just spawned next to a crowd in free for all or Gun Game rooms, a bot mostly heads out into the map first
struct SpawnRun { void* actor; DWORD at, until, fightRollAt; float from[3], hp; bool rolled; };
static SpawnRun g_spawnRun[MAX_BOTS];
static bool SpawnEscaping(int i, DWORD now) { return g_spawnRun[i].until && (int)(now - g_spawnRun[i].until) < 0; }

// Dead bots wait for the respawn delay, then a fresh actor takes their place at a spawn point.
// Held bots are out of play during half time or a round reset and respawn when play resumes.
// Eliminated bots stay dead until the next round.
Life g_life[MAX_BOTS];

// Checks for bots out of HP but stuck in the air, or standing on someone
Unstick g_unstick[MAX_BOTS];

// Walks between nearby spots while fighting is over
Roam g_roam[MAX_BOTS];

Puppet g_puppet[MAX_BOTS];
// Movement input the master's game last gave each bot
float g_sentMove[MAX_BOTS][2];
DWORD g_sentMoveAt[MAX_BOTS];

static const uint32_t PLASMA_SWORDS[] = { 2000000, 2000001, 2000512, 2000513, 2000510, 2000504, 2000007, 2000615, 2000503 };
static const uint32_t COUNTER_SWORDS[] = { 2000002, 2000009, 2000506, 2000012 };
static const uint32_t BATS[] = { 2000003, 2000502, 2000507, 2000614 };
static const uint32_t KATANAS[] = { 2000004, 2000609, 2000612 };
static const uint32_t SIGMA_BLADES[] = { 2000608, 2000610, 2000611 };

template <size_t N> static bool InList(uint32_t id, const uint32_t (&list)[N])
{
    for (size_t i = 0; i < N; i++) if (list[i] == id) return true;
    return false;
}

static uint32_t HeldItem(void* actor)
{
    void* c = WeaponContainer(actor);
    int slot = 0;
    if (c) api->ReadMemory((char*)c + 0x14, &slot, 4);
    return api->GetWeapon(actor, slot);
}

// Held weapon slot, -1 when none is held
int HeldSlot(void* actor)
{
    void* c = WeaponContainer(actor);
    uint32_t slot = 0xFFFFFFFF;
    if (c) api->ReadMemory((char*)c + 0x14, &slot, 4);
    return slot < 3 ? (int)slot : -1;
}

// How a bot fights with a melee weapon, picked by the server from the weapon's script
enum { MS_UNKNOWN, MS_PLASMA, MS_COUNTER, MS_BAT, MS_TWIN, MS_VITAL, MS_SPY, MS_COUNT };

// Loadouts the server lists for its bots at the end of the match briefing; the second form adds melee styles,
// the third adds costumes
static const uint32_t SBL_MAGIC = 0x314C4253;
static const int SBL_ENTRY = 28;
static const uint32_t SBL2_MAGIC = 0x324C4253;
static const int SBL2_ENTRY = 32;
static const uint32_t SBL3_MAGIC = 0x334C4253;
static const int SBL3_ENTRY = 60;
enum { WC_NONE, WC_MELEE, WC_AUTO, WC_SEMI, WC_CHARGE, WC_LAUNCHER, WC_INSTALL };
enum { INSTALL_NONE, INSTALL_SENTRY, INSTALL_FORCE, INSTALL_NELL };
// hold: fired by keeping the trigger held. bomb: thrown bombs. snipe: keeps its distance. flex: fights at
// middle or long range. reach: fights from a little further off than most. lob: shots fall in an arc.
// wall: hits through walls up close. install: what the weapon places, it is never fought with.
// spread: shots spread wider the longer the trigger stays down. head: chance a shot goes for the head.
// charge: how long the trigger is held for a full power shot.
struct WeaponInfo { int cls; float range; bool heavy, right, hold, bomb, snipe, flex, reach, lob, wall; int install; bool spread; float head; DWORD charge; };

// A weapon the bot shoots at enemies with
static bool IsGun(const WeaponInfo& w) { return w.cls > WC_MELEE && w.cls != WC_INSTALL; }

// How a bot fights with a weapon of the given item type; 0xFF is unknown
static WeaponInfo Classify(uint32_t item, uint8_t type)
{
    WeaponInfo w = { WC_NONE, 0.0f, false, false };
    if (!item) return w;
    if (type == 0xFF)
    {
        w.cls = WC_MELEE;
        w.range = ATTACK_RANGE;
        w.heavy = InList(item, PLASMA_SWORDS) || InList(item, COUNTER_SWORDS) || InList(item, BATS) || InList(item, SIGMA_BLADES);
        w.right = InList(item, PLASMA_SWORDS) || InList(item, BATS) || InList(item, KATANAS);
        return w;
    }
    switch (type)
    {
    case 0:  case 13: w = { WC_MELEE, ATTACK_RANGE, true, true }; break;
    case 1:  w = { WC_MELEE, ATTACK_RANGE, true, false }; break;
    case 14: w = { WC_MELEE, ATTACK_RANGE, false, true }; break;
    case 26: w = { WC_MELEE, ATTACK_RANGE, false, false }; break;
    case 20: w = { WC_MELEE, 250.0f, false, false }; break;
    case 24: w = { WC_MELEE, ATTACK_RANGE, false, true }; break;
    case 2:  w = { WC_AUTO, 2100.0f }; w.reach = true; break;
    case 5:  w = { WC_AUTO, 1700.0f }; w.hold = true; break;
    case 16: w = { WC_AUTO, 3400.0f }; w.flex = true; w.reach = true; w.spread = true; break;
    case 32: w = { WC_AUTO, 1000.0f }; break;
    case 3:  w = { WC_SEMI, 1400.0f }; break;
    case 4:  w = { WC_SEMI, 3600.0f }; w.flex = true; w.head = 0.15f; break;
    case 22: w = { WC_SEMI, 1200.0f }; break;
    case 21: w = { WC_AUTO, 2200.0f }; break;
    case 23: case 27: w = { WC_SEMI, 600.0f }; break;
    case 28: w = { WC_SEMI, 2600.0f }; w.reach = true; break;
    case 6:
        w = { WC_CHARGE, 5000.0f }; w.snipe = true;
        if (item / 10000 % 100 == 3) { w.head = 0.5f; w.charge = 1000; }
        else w.charge = 825;
        break;
    case 7:  w = { WC_LAUNCHER, 3900.0f }; w.snipe = true; w.charge = 1500; break;
    case 10: w = { WC_LAUNCHER, 2000.0f }; w.lob = true; break;
    case 29: case 30: w = { WC_LAUNCHER, 1200.0f }; w.bomb = true; break;
    case 12: w = { WC_AUTO, 600.0f }; w.hold = true; w.wall = true; break;
    case 8:  w = { WC_INSTALL, 0.0f }; w.install = INSTALL_SENTRY; break;
    case 9:  w = { WC_INSTALL, 0.0f }; w.install = INSTALL_FORCE; break;
    case 19: w = { WC_INSTALL, 0.0f }; w.install = INSTALL_NELL; break;
    }
    return w;
}

// Melee style by item type when the server names none; 0xFF falls back to the known item lists
static uint8_t StyleOfType(uint32_t item, uint8_t type)
{
    if (type == 0xFF)
        return InList(item, PLASMA_SWORDS) ? MS_PLASMA : InList(item, COUNTER_SWORDS) ? MS_COUNTER : InList(item, BATS) ? MS_BAT : MS_UNKNOWN;
    switch (type)
    {
    case 0:  return MS_PLASMA;
    case 1:  return MS_COUNTER;
    case 13: return MS_BAT;
    case 20: return MS_VITAL;
    case 24: return MS_SPY;
    case 26: return MS_TWIN;
    }
    return MS_UNKNOWN;
}

// What each bot carries, read from its weapon slots
struct Kit { WeaponInfo w[3]; uint8_t style[3]; bool skill; };
static Kit g_kit[MAX_BOTS];

// Gun Game: items last seen in a bot's slots, the slot holding the Vital Shock, and the hold of it on a target
struct GgBot
{
    uint32_t item[3] = { 0, 0, 0 };
    int vital = -1;
    void* target = 0;
    int targetTier = 0;
    DWORD until = 0;
    DWORD rollAt = 0;
};
static GgBot g_gg[MAX_BOTS];
static bool g_ggOn;

// What a bot used since the last report: lowest SP, SP used, moves held back for want of SP,
// reloads, and guns or bombs run dry
struct Usage { float spLow, spUsed; int spShort, reloads, dryOut; DWORD at; };
static Usage g_usage[MAX_BOTS];
static int g_usageNotes;
Gun g_gun[MAX_BOTS];

// Placing installs: walks to the spot for a sentry gun, or drops one where it stands in a busy fight, in a
// crowd, in a doorway or at the top of stairs. Switches to the weapon, places it facing the way picked,
// then goes back to its gun. Each kind waits a while before it is placed again.
enum { PLACE_NONE, PLACE_GO, PLACE_SWITCH, PLACE_SET, PLACE_AFTER };
// Installs go down with a single press of the trigger
static const DWORD INSTALL_PRESS_MS = 150;
static const DWORD INSTALL_BUILD_WAIT_MS = 9000;
// mag is the install's magazine when the trigger went down; it drops once the install is down
struct Placer { int step, slot, mag, presses; DWORD at, until, checkAt, nextAny, next[3]; float spot[3], face[3]; bool combat; };
static Placer g_place[MAX_BOTS];

// What each bot knows of its enemies: the one it watches, where and when it last saw it, which way it went
// and who hit it last. Also what it heard: the enemy that attacked close by, where to go see a noise or
// a fight, when it may fight an enemy it just spotted, and its looking around.
Sense g_sense[MAX_BOTS];
// Where each bot goes while no enemy is in sight
static BrainState g_brain[MAX_BOTS];
// How the last walk went, for the goal it was walking to
struct Walked { Vec3 goal; bool atGoal, unreachable, set; };
static Walked g_walked[MAX_BOTS];
// Teamplay timings, the enemy a teammate called for help against and who the bot follows
Team g_team[MAX_BOTS];

// Where each bot looks, eased toward what it aims at so shots trail a moving target a little.
// The game points a bot's gun along it; once it goes stale the bot looks the way it walks.
static const DWORD AIM_HOLD_MS = 300;
struct Aim { float yaw, pitch, dist; DWORD at; float walk[3]; bool hasWalk; };
static Aim g_aim[MAX_BOTS];

void TrackAim(int i, const float* eye, const float* want, DWORD now, bool snap)
{
    Aim& a = g_aim[i];
    float dx = want[0] - eye[0], dy = want[1] - eye[1], dz = want[2] - eye[2];
    float flat = sqrtf(dx * dx + dz * dz);
    float dist = sqrtf(flat * flat + dy * dy);
    if (!_finite(dist) || dist < 1.0f) return;
    float yaw = atan2f(dz, dx), pitch = atan2f(dy, flat);
    DWORD dt = now - a.at;
    if (!a.at || dt > AIM_HOLD_MS)
    {
        a.yaw = a.hasWalk ? atan2f(a.walk[2], a.walk[0]) : yaw;
        a.pitch = 0.0f;
        dt = 16;
    }
    // Straight above or below the way to turn is noise, it keeps facing as it was
    if (flat < 40.0f) yaw = a.yaw;
    float k = snap ? 1.0f : (dt > 100 ? 100 : dt) * 0.012f;
    if (k > 1.0f) k = 1.0f;
    float turn = yaw - a.yaw;
    while (turn > 3.14159265f) turn -= 6.28318531f;
    while (turn < -3.14159265f) turn += 6.28318531f;
    a.yaw += turn * k;
    a.pitch += (pitch - a.pitch) * k;
    a.dist = dist;
    a.at = now ? now : 1;
}

// The way the bot looks, false once the aim went stale
bool AimDir(int i, DWORD now, float* d)
{
    const Aim& a = g_aim[i];
    if (!a.at || now - a.at > AIM_HOLD_MS) return false;
    float c = cosf(a.pitch);
    d[0] = cosf(a.yaw) * c;
    d[1] = sinf(a.pitch);
    d[2] = sinf(a.yaw) * c;
    return true;
}

// The flat way the bot looks, false once the aim went stale
static bool AimFlat(int i, DWORD now, float* d)
{
    float a[3];
    if (!AimDir(i, now, a)) return false;
    float len = sqrtf(a[0] * a[0] + a[2] * a[2]);
    if (len < 0.01f) return false;
    d[0] = a[0] / len; d[1] = 0.0f; d[2] = a[2] / len;
    return true;
}

static void NoteWalk(int i, const float* d)
{
    float len = sqrtf(d[0] * d[0] + d[2] * d[2]);
    if (!_finite(len) || len < 0.01f) return;
    g_aim[i].walk[0] = d[0] / len;
    g_aim[i].walk[1] = 0.0f;
    g_aim[i].walk[2] = d[2] / len;
    g_aim[i].hasWalk = true;
}

// Stands and looks around for a while, turning first toward dir (x, z) when given
static void StartLook(int i, const float* dir, DWORD now, DWORD ms)
{
    Sense& s = g_sense[i];
    const Aim& a = g_aim[i];
    s.lookYaw = a.hasWalk ? atan2f(a.walk[2], a.walk[0]) : 0.0f;
    s.lookBase = dir && dir[0] * dir[0] + dir[1] * dir[1] > 1.0f ? atan2f(dir[1], dir[0]) : s.lookYaw;
    s.lookSide = Rand() % 2 ? 1.0f : -1.0f;
    s.lookAt = s.lookTick = now;
    s.lookEnd = now + ms;
}

RosterBot* RosterOf(void* actor);

static void SetupKit(int i, void* bot)
{
    RosterBot* rb = RosterOf(bot);
    const BotKit* k = rb ? KitOf(rb->lo) : 0;
    for (int s = 0; s < 3; s++)
    {
        uint32_t item = api->GetWeapon(bot, s);
        bool listed = k && k->weapons[s] == item;
        g_kit[i].w[s] = Classify(item, listed ? k->type[s] : 0xFF);
        g_kit[i].style[s] = listed ? k->style[s] : StyleOfType(item, 0xFF);
        if (g_kit[i].style[s] >= MS_COUNT) g_kit[i].style[s] = MS_UNKNOWN;
    }
    g_kit[i].skill = k && k->skill;
}

// Puts the server's loadout on the bot, a sword when it has none
static void EquipLoadout(void* bot, const BotKit* k)
{
    int sel = -1, held = HeldSlot(bot), order[3], n = 0;
    // The held slot goes last, a held weapon can only be swapped while another slot has one
    for (int s = 0; s < 3; s++) if (s != held) order[n++] = s;
    if (held >= 0) order[n++] = held;
    for (int o = 0; k && o < n; o++)
    {
        int s = order[o];
        if (!k->weapons[s]) continue;
        if (!api->EquipWeapon(bot, s, k->weapons[s], 0)) continue;
        if (sel < 0 || (Classify(k->weapons[s], k->type[s]).cls == WC_MELEE && Classify(k->weapons[sel], k->type[sel]).cls != WC_MELEE)) sel = s;
    }
    if (sel < 0)
    {
        api->EquipWeapon(bot, 0, ITEM_SWORD, 1);
        sel = 0;
    }
    else api->EquipWeapon(bot, sel, k->weapons[sel], 1);
    for (int s = 0; s < 3; s++)
        if (s != sel && !(k && k->weapons[s]) && api->GetWeapon(bot, s)) api->ClearWeaponSlot(bot, s);
    if (k && k->skill) api->EquipSkill(bot, 0, k->skill);
    RefreshWeapons(bot);
}

static int AddBot(void* actor)
{
    for (int i = 0; i < MAX_BOTS; i++)
        if (!g_bots[i])
        {
            g_bots[i] = actor;
            g_nextAttack[i] = GetTickCount();
            g_swing[i] = Swing();
            g_melee[i] = Melee();
            g_melee[i].aggro = 0.75f + (Rand() % 51) / 100.0f;
            g_melee[i].flair = 0.7f + (Rand() % 61) / 100.0f;
            g_move[i] = Move();
            g_botNav[i] = BotNavState();
            g_life[i] = Life();
            g_unstick[i] = Unstick();
            g_roam[i] = Roam();
            g_puppet[i] = Puppet();
            g_sentMoveAt[i] = 0;
            g_gun[i] = Gun();
            g_place[i] = Placer();
            g_aim[i] = Aim();
            g_gg[i] = GgBot();
            g_sense[i] = Sense();
            g_team[i] = Team();
            g_walked[i] = Walked();
            g_spawnRun[i] = SpawnRun();
            BrainReset(g_brain[i], GetTickCount());
            g_gun[i].pendingSlot = -1;
            g_gun[i].skillAt = GetTickCount() + 5000 + Rand() % 10000;
            SetupKit(i, actor);
            return i;
        }
    return -1;
}


int BotIndex(void* actor)
{
    for (int i = 0; i < MAX_BOTS; i++) if (actor && g_bots[i] == actor) return i;
    return -1;
}

RosterBot* RosterOf(void* actor)
{
    for (int i = 0; i < MAX_ROSTER; i++) if (actor && g_roster[i].used && g_roster[i].actor == actor) return &g_roster[i];
    return 0;
}

RosterBot* RosterByLo(uint32_t lo)
{
    for (int i = 0; i < MAX_ROSTER; i++) if (g_roster[i].used && g_roster[i].lo == lo) return &g_roster[i];
    return 0;
}

// Stable role from server id (same on all clients): attack, defend or support
enum { ROLE_ATTACK, ROLE_DEFEND, ROLE_SUPPORT, ROLE_COUNT };
static int RoleOf(int i)
{
    RosterBot* rb = g_bots[i] ? RosterOf(g_bots[i]) : 0;
    return rb ? (int)((rb->lo / 2) % ROLE_COUNT) : ROLE_ATTACK;
}

static const uintptr_t ADDR_P2P_EVENT_RECV  = 0xAFE210;
static const uintptr_t ADDR_CHANGE_MASTER   = 0xACB400;
static const uintptr_t ADDR_APPLY_DAMAGE    = 0x455330;
static void* g_local;
bool g_inLobby;


static void NavLog(const char* text) { BOT_LOG("%s", text); }

// The map's scenes are collected while the game loads it, the navmesh is made in the background afterwards.
// The static scenes load first and the dynamic ones right after; some maps keep their floors in a dynamic scene.
// The game functions take thiscall stack arguments they pop themselves (1, 1 and 3)
typedef void (__fastcall* LoadStaticSceneFn)(void* self, void* edx, void* arg);
typedef int  (__fastcall* LoadSceneFn)(void* self, void* edx, const char* path, void* arg2, void* arg3);
static LoadStaticSceneFn OrigLoadStaticScene;
static LoadStaticSceneFn OrigLoadDynamicScene;
static LoadSceneFn       OrigLoadScene;
static bool              g_collectScenes;

static void __fastcall HookLoadStaticScene(void* self, void* edx, void* arg)
{
    MapNavBegin();
    g_navMesh = 0;
    g_collectScenes = true;
    OrigLoadStaticScene(self, edx, arg);
    g_collectScenes = false;
    if (!OrigLoadDynamicScene) MapNavEnd();
}

static void __fastcall HookLoadDynamicScene(void* self, void* edx, void* arg)
{
    g_collectScenes = true;
    OrigLoadDynamicScene(self, edx, arg);
    g_collectScenes = false;
    MapNavEnd();
}

// Copies the path when it is a readable string ending in .scn
static bool ReadScenePath(const char* path, char* out, size_t cap)
{
    size_t n = 0;
    __try
    {
        while (n + 1 < cap && path[n]) { out[n] = path[n]; n++; }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    out[n] = 0;
    return n > 4 && _stricmp(out + n - 4, ".scn") == 0;
}

static int __fastcall HookLoadScene(void* self, void* edx, const char* path, void* arg2, void* arg3)
{
    char name[260];
    if (g_collectScenes && path && ReadScenePath(path, name, sizeof(name))) MapNavAddScene(name);
    return OrigLoadScene(self, edx, path, arg2, arg3);
}

// The game turns the actor along the input direction, so it only gets the flat part; guns aim where the bot looks
bool SendInput(void* actor, int cmd, float* dir)
{
    int i = BotIndex(actor);
    if (i >= 0 && cmd == INPUT_MOVE && dir) NoteWalk(i, dir);
    // Fast running only takes moves and jumps; anything else ends it first
    if (cmd != INPUT_MOVE && cmd != INPUT_JUMP && cmd != INPUT_FASTRUN && cmd != INPUT_FASTRUN_END &&
        ActionId(actor) == STATE_FASTRUN)
        SendInput(actor, INPUT_FASTRUN_END, dir);
    if (g_syncHost) NoteInput(actor, cmd, dir);
    float flat[3] = { 0, 0, 0 };
    if (dir)
    {
        float len = sqrtf(dir[0] * dir[0] + dir[2] * dir[2]);
        if (_finite(len) && len >= 0.01f) { flat[0] = dir[0] / len; flat[2] = dir[2] / len; }
    }
    __try { ((void (__fastcall*)(void*, void*, int, float*))0x451490)(actor, 0, cmd, dir ? flat : dir); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Drops any movement input so the actor settles into its standing animation
void StandStill(void* actor)
{
    float zero[3] = { 0, 0, 0 };
    SendInput(actor, INPUT_STOP, zero);
}

// Turns the actor to a horizontal direction, weapon input swings the way it faces
void FaceDir(void* actor, const float* d)
{
    int i = BotIndex(actor);
    if (i >= 0) NoteWalk(i, d);
    __try { (*(void (__fastcall***)(void*, void*, float, float, float))actor)[0x88 / 4](actor, 0, d[0], 0.0f, d[2]); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static const float CHEST_HEIGHT = 100.0f;
static const float HEAD_HEIGHT = 160.0f;
static const DWORD HEAD_RETRY_MS = 3000;    // a missed head shot waits this long or up to twice it to try again

static bool DirTo(const float* from, const Vec3& to, float* d)
{
    float dx = to.x - from[0], dz = to.z - from[2];
    float len = sqrtf(dx * dx + dz * dz);
    if (len < 1.0f) return false;
    d[0] = dx / len; d[1] = 0.0f; d[2] = dz / len;
    return true;
}

bool Due(DWORD now, DWORD t) { return (int)(now - t) >= 0; }
static bool Chance(float p) { return p > 0.0f && (float)(Rand() % 10000) < p * 10000.0f; }

// Heavy: press, hold past 200 ms, release. Right: press and release quickly. Fire: press, hold, release,
// with a tap released before the long press. Returns true once it ended
static bool StepSwing(void* bot, Swing& w, DWORD now, bool& ok)
{
    DWORD t = now - w.start;
    FaceDir(bot, w.dir);
    if (w.kind == SWING_FIRE)
    {
        if (w.step == 0) { ok = SendInput(bot, INPUT_ATTACK1_DOWN, w.dir); w.step = 1; return false; }
        if (t < w.hold)
        {
            if (w.step == 1 && t >= 200) { ok = SendInput(bot, INPUT_ATTACK1_LONG, w.dir); w.step = 2; }
            else ok = SendInput(bot, INPUT_ATTACK1_HOLD, w.dir);
            return false;
        }
        if (w.step == 1) ok = SendInput(bot, INPUT_MELEE_WEAK, w.dir);
        if (ok) ok = SendInput(bot, INPUT_ATTACK1_END, w.dir);
    }
    else if (w.kind == SWING_HEAVY)
    {
        if (w.step == 0) { ok = SendInput(bot, INPUT_ATTACK1_DOWN, w.dir); w.step = 1; return false; }
        if (t < 550)
        {
            if (w.step == 1 && t >= 250) { ok = SendInput(bot, INPUT_ATTACK1_LONG, w.dir); w.step = 2; }
            else ok = SendInput(bot, INPUT_ATTACK1_HOLD, w.dir);
            return false;
        }
        ok = SendInput(bot, INPUT_ATTACK1_END, w.dir);
    }
    else
    {
        if (w.step == 0) { ok = SendInput(bot, INPUT_ATTACK2_DOWN, w.dir); w.step = 1; return false; }
        if (t < 100) { ok = SendInput(bot, INPUT_ATTACK2_HOLD, w.dir); return false; }
        ok = SendInput(bot, INPUT_ATTACK2_TAP, w.dir);
        if (ok) ok = SendInput(bot, INPUT_ATTACK2_END, w.dir);
    }
    w.kind = SWING_NONE;
    return true;
}

// Rushing bots often use heavy or right click swings their weapon has, otherwise a weak swing
static void StartAttack(int i, void* bot, const float* d, bool rush, DWORD cooldown, DWORD now, bool& ok)
{
    FaceDir(bot, d);
    int kind = SWING_NONE;
    if (rush)
    {
        int hs = HeldSlot(bot);
        bool heavy = hs >= 0 && g_kit[i].w[hs].heavy;
        bool right = hs >= 0 && g_kit[i].w[hs].right;
        if (right && rand() % 100 < RIGHT_CHANCE) kind = SWING_RIGHT;
        else if (heavy && rand() % 100 < HEAVY_CHANCE) kind = SWING_HEAVY;
    }
    if (kind == SWING_NONE)
    {
        float dir[3] = { d[0], 0.0f, d[2] };
        ok = SendInput(bot, INPUT_MELEE_WEAK, dir);
        g_nextAttack[i] = now + cooldown;
        return;
    }
    Swing& w = g_swing[i];
    w.kind = kind;
    w.start = now;
    w.step = 0;
    w.cooldown = cooldown;
    w.target = 0;
    w.dir[0] = d[0]; w.dir[1] = 0.0f; w.dir[2] = d[2];
    StepSwing(bot, w, now, ok);
}

// Releases any held button and stands still
void EndSwing(int i, void* bot)
{
    float zero[3] = { 0, 0, 0 };
    Puppet& pp = g_puppet[i];
    Melee& m = g_melee[i];
    if (g_swing[i].kind == SWING_HEAVY || g_swing[i].kind == SWING_FIRE || pp.hold1 || m.held1) SendInput(bot, INPUT_ATTACK1_END, zero);
    if (g_swing[i].kind == SWING_RIGHT || pp.hold2 || m.held2) SendInput(bot, INPUT_ATTACK2_END, zero);
    if (g_gun[i].skillEnd) { SendInput(bot, INPUT_SKILL_END, zero); g_gun[i].skillEnd = 0; }
    g_swing[i].kind = SWING_NONE;
    m.move = MV_NONE;
    m.then = FU_NONE;
    m.held1 = m.held2 = false;
    pp.hold1 = pp.hold2 = pp.walking = false;
    pp.qCount = 0;
    SendInput(bot, INPUT_STOP, zero);
}

bool RespawnFresh(int i, void* bot, DWORD now);

static const float MELEE_SWITCH_RANGE = 350.0f;
static const float GUN_HEIGHT = 600.0f;
static const DWORD SWITCH_MS = 800;

// Selects the weapon slot right away, without the switch animation
void SelectSlot(void* bot, int slot)
{
    void* c = WeaponContainer(bot);
    if (!c) return;
    __try { ((void (__fastcall*)(void*, void*, unsigned))0x803E60)(c, 0, (unsigned)slot); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Starts switching to the slot, true while a switch is under way
static bool SwitchTo(int i, void* bot, int slot, DWORD now)
{
    Gun& g = g_gun[i];
    if (slot < 0 || HeldSlot(bot) == slot) { g.pendingSlot = -1; return false; }
    if (!Due(now, g.switchAt)) return true;
    float zero[3] = { 0, 0, 0 };
    if (g.pendingSlot == slot)
    {
        // The switch input did not take
        SelectSlot(bot, slot);
        BOT_LOG("bot %p: weapon switch input ignored, slot %d selected directly (held %d)", bot, slot, HeldSlot(bot));
        g.pendingSlot = -1;
    }
    else
    {
        SendInput(bot, INPUT_SLOT1 + slot, zero);
        g.pendingSlot = slot;
    }
    g.switchAt = now + SWITCH_MS;
    g.cycles = 0;
    if (!Due(g_nextAttack[i], now + 500)) g_nextAttack[i] = now + 500;
    return true;
}

// Melee up close unless a gun that hits through walls reaches; otherwise the gun with the shortest range
// that still reaches, or the longest one. The held weapon stays while it still suits the distance.
// Weapons that place things are never picked.
static int PickSlot(int i, float dist, int held)
{
    const Kit& k = g_kit[i];
    uint8_t dry = g_gun[i].dry;
    int vital = g_gg[i].vital;
    if (held == vital) held = -1;
    int melee = -1, best = -1, longest = -1, wall = -1;
    for (int s = 0; s < 3; s++)
    {
        const WeaponInfo& w = k.w[s];
        if (w.cls == WC_NONE || w.cls == WC_INSTALL || s == vital) continue;
        if (w.cls == WC_MELEE) { if (melee < 0) melee = s; continue; }
        if (dry & (1 << s)) continue;
        if (w.wall && wall < 0) wall = s;
        if (w.range >= dist && (best < 0 || w.range < k.w[best].range)) best = s;
        if (longest < 0 || w.range > k.w[longest].range) longest = s;
    }
    if (held >= 0 && k.w[held].cls == WC_INSTALL) held = -1;
    bool fighting = held >= 0 && k.w[held].cls == WC_MELEE && dist <= MELEE_SWITCH_RANGE;
    if (wall >= 0 && dist <= k.w[wall].range && !fighting) return wall;
    if (held >= 0 && k.w[held].cls == WC_MELEE)
    {
        if (dist <= MELEE_SWITCH_RANGE * 1.6f || longest < 0) return held;
    }
    else if (held >= 0 && k.w[held].cls != WC_NONE && !(dry & (1 << held)))
    {
        if ((melee < 0 || dist > MELEE_SWITCH_RANGE * 0.8f) && (dist <= k.w[held].range || held == longest)) return held;
    }
    if (melee >= 0 && dist <= MELEE_SWITCH_RANGE) return melee;
    if (best >= 0) return best;
    if (longest >= 0) return longest;
    if (melee < 0 && vital >= 0) return vital;
    return melee >= 0 ? melee : held;
}

// Clear line from the eyes at one position to the chest at another over the map's collision
static bool Visible(const float* from, const float* to)
{
    const Sight* s = MapSightGet();
    if (!s) return true;
    Vec3 a = { from[0], from[1] + EYE_HEIGHT, from[2] }, b = { to[0], to[1] + CHEST_HEIGHT, to[2] };
    float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    float len = sqrtf(dx * dx + dy * dy + dz * dz);
    if (len <= 60.0f) return true;
    // Pulled in at both ends so walls the bot or target stands against don't count
    float k = 30.0f / len;
    a.x += dx * k; a.y += dy * k; a.z += dz * k;
    b.x -= dx * k; b.y -= dy * k; b.z -= dz * k;
    return !s->Blocked(a, b);
}

// Nothing stands between two close fighters at eye or waist height, so the bot doesn't stop
// to hit a thin wall with someone behind it
static const float WAIST_HEIGHT = 60.0f;
static bool Open(const float* from, const float* to)
{
    const Sight* s = MapSightGet();
    if (!s) return true;
    Vec3 a = { from[0], from[1] + EYE_HEIGHT, from[2] }, b = { to[0], to[1] + EYE_HEIGHT, to[2] };
    if (s->Blocked(a, b)) return false;
    if (fabsf(to[1] - from[1]) > WAIST_HEIGHT) return true;
    a.y = from[1] + WAIST_HEIGHT;
    b.y = to[1] + WAIST_HEIGHT;
    return !s->Blocked(a, b);
}

// Visible, checked every 200 ms; close by, the line must also be open at body height
static bool InSight(int i, const float* from, const float* to, void* target, DWORD now)
{
    Gun& g = g_gun[i];
    if (g.sightOf == target && !Due(now, g.sightAt)) return g.sight;
    bool clear = Visible(from, to);
    g.sightOf = target;
    g.sight = clear;
    g.open = clear && Open(from, to);
    g.sightAt = now + 200;
    return clear;
}

// The cached body height check from the last InSight on the same target
static bool InOpen(int i, void* target)
{
    return g_gun[i].sightOf == target && g_gun[i].open;
}

// Shots fired before a bot reloads, its magazine is unknown
static int ReloadAfter(const WeaponInfo& w)
{
    if (w.hold) return 2;
    return w.cls == WC_AUTO ? 3 : w.cls == WC_SEMI ? 6 : w.cls == WC_CHARGE ? 2 : 3;
}

// The game's rounds for a weapon: loaded, magazine size and rounds left to load (-1 when endless)
typedef int (__fastcall* AmmoGetFn)(void* weapon, void* edx);
typedef void (__fastcall* AmmoSetFn)(void* weapon, void* edx, int value);
typedef void (__fastcall* AmmoFillFn)(void* weapon, void* edx);
static const AmmoGetFn AmmoLoaded = (AmmoGetFn)0x7FF690;
static const AmmoGetFn AmmoLeft = (AmmoGetFn)0x7FF660;
static const AmmoGetFn AmmoSize = (AmmoGetFn)0x7FF7F0;
static const AmmoSetFn AmmoSetLoaded = (AmmoSetFn)0x801C90;
static const AmmoFillFn AmmoFill = (AmmoFillFn)0x7FF240;
struct Ammo { int mag, cap, reserve; };
static int g_ammoNotes;

static void* SlotWeapon(void* actor, int slot)
{
    void* c = WeaponContainer(actor);
    void* w = 0;
    if (c && slot >= 0 && slot < 3) api->ReadMemory((char*)c + 8 + slot * 4, &w, 4);
    return w;
}

static bool ReadAmmo(void* weapon, Ammo& a)
{
    __try
    {
        a.cap = AmmoSize(weapon, 0);
        a.mag = AmmoLoaded(weapon, 0);
        a.reserve = AmmoLeft(weapon, 0);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Rounds in the held gun, false when it has no magazine or it can't be read.
// A magazine never set is filled once a life so the bot starts loaded like a player.
static bool HeldAmmo(int i, void* bot, Ammo& a)
{
    int slot = HeldSlot(bot);
    if (slot < 0 || g_kit[i].w[slot].cls <= WC_MELEE) return false;
    void* weapon = SlotWeapon(bot, slot);
    if (!weapon || !ReadAmmo(weapon, a) || a.cap <= 0) return false;
    Gun& g = g_gun[i];
    uint8_t bit = (uint8_t)(1 << slot);
    if (a.mag < 0 && !(g.ammoSet & bit))
    {
        g.ammoSet |= bit;
        __try { AmmoFill(weapon, 0); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        ReadAmmo(weapon, a);
        BOT_LOG("bot %p slot %d magazine was unset, filled to %d/%d", bot, slot, a.mag, a.cap);
    }
    if (a.mag < 0) return false;
    // Bombs are thrown once a life with nothing to reload
    bool bomb = g_kit[i].w[slot].bomb;
    if (bomb)
    {
        if (!(g.ammoSeen & bit) && a.mag > 1)
        {
            __try { AmmoSetLoaded(weapon, 0, 1); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (g.dry & bit) a.mag = 0;
        if (a.mag > 1) a.mag = 1;
        a.cap = 1;
        a.reserve = 0;
    }
    if (!(g.ammoSeen & bit))
    {
        g.ammoSeen |= bit;
        if (g_ammoNotes < 200)
        {
            g_ammoNotes++;
            BOT_LOG("bot %p slot %d item %u magazine %d/%d reserve %d", bot, slot, api->GetWeapon(bot, slot), a.mag, a.cap, a.reserve);
        }
    }
    if (a.mag == 0 && a.reserve == 0 && !(g.dry & bit))
    {
        g.dry |= bit;
        g_usage[i].dryOut++;
    }
    return true;
}

static bool Reloading(void* bot)
{
    return ActionId(bot) == STATE_RELOAD;
}

// Whether to reload the held gun: always when empty, otherwise after the gun has rested a moment with the
// magazine under the given share of full. Counts bursts instead when the magazine can't be read.
static bool WantReload(int i, void* bot, float below, DWORD now)
{
    Gun& g = g_gun[i];
    if (!Due(now, g.reloadAt)) return false;
    Ammo a;
    if (!HeldAmmo(i, bot, a)) return g.cycles > 0 && now - g.lastShot > 1500;
    if (a.mag >= a.cap || a.reserve == 0 || Reloading(bot)) return false;
    if (a.mag == 0) return true;
    return now - g.lastShot > 1500 && (float)a.mag < (float)a.cap * below;
}

static void PressReload(int i, void* bot, DWORD now, bool& ok)
{
    float zero[3] = { 0, 0, 0 };
    Gun& g = g_gun[i];
    ok = SendInput(bot, INPUT_RELOAD, zero);
    g.reloadAt = now + 900;
    g.cycles = 0;
    g_usage[i].reloads++;
    if (g_ammoNotes < 200)
    {
        Ammo a;
        if (HeldAmmo(i, bot, a))
        {
            g_ammoNotes++;
            BOT_LOG("bot %p reloads slot %d at %d/%d", bot, HeldSlot(bot), a.mag, a.cap);
        }
    }
}

// How close in a bot goes before it stops to shoot, as a share of the gun's range.
// Guns for middle or long range pick one of the two each time.
static float KeepShare(const WeaponInfo& w)
{
    if (w.wall) return 0.5f;
    if (w.flex) return Rand() % 2 ? 0.35f : 0.65f;
    if (w.snipe) return 0.65f;
    if (w.reach) return 0.7f;
    return 0.6f;
}

// Bombs thrown lately, where they are thought to lie and who threw them
static const int MAX_BOMBS = 16;
static const DWORD BOMB_LIFE_MS = 5000;
static const float BOMB_THROW = 600.0f;
struct Bomb { float pos[3]; DWORD at; int owner; uint32_t serial; };
static Bomb g_bombs[MAX_BOMBS];
static uint32_t g_bombSerial;

static void AddBomb(const float* from, const float* dir, float dist, int owner, DWORD now)
{
    Bomb* slot = &g_bombs[0];
    for (int k = 0; k < MAX_BOMBS; k++)
        if (!g_bombs[k].serial || g_bombs[k].serial < slot->serial) slot = &g_bombs[k];
    if (dist > BOMB_THROW) dist = BOMB_THROW;
    slot->pos[0] = from[0] + dir[0] * dist;
    slot->pos[1] = from[1];
    slot->pos[2] = from[2] + dir[2] * dist;
    slot->at = now;
    slot->owner = owner;
    slot->serial = ++g_bombSerial;
}

static bool IsBomber(uint32_t item)
{
    return item / 1000000 == 2 && item / 10000 % 100 == 5 && item % 10000 != 1;
}

// Each burst is off by a new error that grows with the distance, less so with long range guns.
// Going all in it aims tighter.
static void RollError(Gun& g, float dist, float range, bool rage)
{
    float k = range >= 2500.0f ? 0.011f : range >= 1600.0f ? 0.018f : 0.028f;
    int r = (int)((25.0f + k * dist) * (rage ? 0.65f : 1.0f));
    g.err[0] = (float)((int)(Rand() % (2 * r + 1)) - r);
    g.err[1] = (float)((int)(Rand() % (r + 1)) - r / 2);
    g.err[2] = (float)((int)(Rand() % (2 * r + 1)) - r);
}

// Mine gun shells: launch speed and the pull that brings them down
static const float LOB_SPEED = 3000.0f;
static const float LOB_GRAVITY = 4000.0f;
static const float LOB_JUMP_RANGE = 1300.0f;   // further off than this a bot mostly fires shells from a forward jump
static const float LOB_JUMP_CHANCE = 0.8f;

// Height above the mark to aim at so a shell fired in an arc comes down on it; the steepest it goes is 45 degrees
static float LobRise(float dist, float dy)
{
    if (dist < 1.0f) return 0.0f;
    float v2 = LOB_SPEED * LOB_SPEED, g = LOB_GRAVITY;
    float disc = v2 * v2 - g * (g * dist * dist + 2.0f * dy * v2);
    float tanA = disc < 0.0f ? 1.0f : (v2 - sqrtf(disc)) / (g * dist);
    if (tanA > 1.0f) tanA = 1.0f;
    float rise = dist * tanA - dy;
    return rise > 0.0f ? rise : 0.0f;
}

// Turns the bot's look toward a target's chest, or its head on a head shot, off by the burst's error;
// above it for shots that arc
static void AimAtTarget(int i, const float* from, const float* to, DWORD now)
{
    const float* e = g_gun[i].err;
    float eye[3] = { from[0], from[1] + EYE_HEIGHT, from[2] };
    float want[3] = { to[0] + e[0], to[1] + CHEST_HEIGHT + e[1], to[2] + e[2] };
    if (g_gun[i].headTry)
    {
        want[0] = to[0] + e[0] * 0.6f;
        want[1] = to[1] + HEAD_HEIGHT + e[1] * 0.4f;
        want[2] = to[2] + e[2] * 0.6f;
    }
    int hs = g_bots[i] ? HeldSlot(g_bots[i]) : -1;
    if (hs >= 0 && g_kit[i].w[hs].lob)
    {
        float dx = want[0] - eye[0], dz = want[2] - eye[2];
        want[1] += LobRise(sqrtf(dx * dx + dz * dz), want[1] - eye[1]);
    }
    TrackAim(i, eye, want, now, false);
}

// Bursts for automatic guns, taps for the others, a long hold for charging ones and a held trigger
// for guns that spin up. Going all in it empties the magazine: holds an automatic's trigger until it
// runs dry and taps the others quickly. Guns that spread the longer they fire are let go and fired
// again at mixed intervals. Charging guns are often held to full power, nearly always fired at once
// back at someone hitting the bot up close. A thrown bomb is noted so the bot gets clear of it.
// Some guns go for the head now and then; a head shot that deals no damage puts off the next try.
static uint32_t ActorLo(void* actor);
static const float QUICK_SHOT_RANGE = 700.0f;  // an attacker this close gets an uncharged shot
static const DWORD QUICK_SHOT_MS = 1500;       // when it hit the bot this recently
static const float QUICK_SHOT_CHANCE = 0.85f;
static const float LOOSE_SHOT_CHANCE = 0.3f;   // otherwise a shot now and then goes off uncharged
static const float LOOSE_SHOT_MID = 0.5f;      // more often at middle range
static const float MID_SHOT_RANGE = 2000.0f;
static void StartFire(int i, void* bot, const WeaponInfo& wi, void* target, const float* from, const float* to, DWORD now, bool& ok)
{
    Swing& w = g_swing[i];
    Gun& g = g_gun[i];
    float dx = to[0] - from[0], dz = to[2] - from[2];
    float len = sqrtf(dx * dx + dz * dz);
    if (len < 1.0f) return;
    if (!AimFlat(i, now, w.dir)) { w.dir[0] = dx / len; w.dir[1] = 0.0f; w.dir[2] = dz / len; }
    bool rage = g_move[i].plan == PLAN_RUSH;
    RollError(g, len, wi.range, rage);
    g.errAt = now;
    w.kind = SWING_FIRE;
    w.start = now;
    w.step = 0;
    w.target = target;
    int cls = wi.cls;
    bool dump = rage && !wi.bomb;
    Ammo am;
    bool known = dump && HeldAmmo(i, bot, am);
    if (g.headTry && (int)(g.landedAt - g.headAt) < 0) g.headAfter = now + HEAD_RETRY_MS + Rand() % HEAD_RETRY_MS;
    g.headTry = wi.head > 0.0f && Due(now, g.headAfter) && Chance(wi.head);
    if (g.headTry) g.headAt = now;
    if (wi.hold) { w.hold = 2500 + Rand() % 2500; w.cooldown = 150 + Rand() % 150; }
    else if (wi.spread)
    {
        int roll = Rand() % 100;
        w.hold = roll < 50 ? 350 + Rand() % 450 : roll < 85 ? 800 + Rand() % 600 : 1400 + Rand() % 800;
        w.cooldown = dump ? 100 + Rand() % 150 : 150 + Rand() % 250;
    }
    else if (wi.charge)
    {
        const Sense& s = g_sense[i];
        bool hurt = len < QUICK_SHOT_RANGE && s.hitLo && s.hitLo == ActorLo(target) && now - s.hitAt <= QUICK_SHOT_MS;
        bool quick = Chance(hurt ? QUICK_SHOT_CHANCE : len < MID_SHOT_RANGE ? LOOSE_SHOT_MID : LOOSE_SHOT_CHANCE);
        w.hold = quick ? 60 : wi.charge + 150 + Rand() % 250;
        if (quick) g.headTry = false;
        if (cls == WC_LAUNCHER) w.cooldown = dump || quick ? 400 + Rand() % 200 : 700 + Rand() % 300;
        else w.cooldown = quick ? 300 + Rand() % 200 : 600 + Rand() % 400;
    }
    else if (cls == WC_AUTO && dump) { w.hold = known ? 6000 : 2000 + Rand() % 1000; w.cooldown = 150 + Rand() % 150; }
    else if (cls == WC_AUTO) { w.hold = 600 + Rand() % 600; w.cooldown = 300 + Rand() % 300; }
    else if (cls == WC_CHARGE) { w.hold = 1200; w.cooldown = 600 + Rand() % 400; }
    else if (cls == WC_LAUNCHER) { w.hold = 60; w.cooldown = dump ? 500 + Rand() % 200 : 900 + Rand() % 300; }
    else if (dump) { w.hold = 60; w.cooldown = 120 + Rand() % 80; }
    else { w.hold = 60; w.cooldown = 350 + Rand() % 350; }
    if (wi.bomb) AddBomb(from, w.dir, len, i, now);
    StepSwing(bot, w, now, ok);
}

// Presses the skill now and then while a target is near and lets go a little later; passive skills ignore it
static void UseSkill(int i, void* bot, float dist, DWORD now, bool& ok)
{
    Gun& g = g_gun[i];
    if (!g_kit[i].skill || !ok) return;
    float zero[3] = { 0, 0, 0 };
    if (g.skillEnd)
    {
        if (!Due(now, g.skillEnd)) return;
        ok = SendInput(bot, INPUT_SKILL_END, zero);
        g.skillEnd = 0;
        g.skillAt = now + 10000 + Rand() % 10000;
    }
    else if (Due(now, g.skillAt) && dist < 1500.0f)
    {
        ok = SendInput(bot, INPUT_SKILL, zero);
        g.skillEnd = now + 1500 + Rand() % 500;
    }
}

// Tracks the bot's death and respawn, true while it can not be driven
static bool BotDown(int i, void* bot, DWORD now)
{
    Life& l = g_life[i];
    if (l.step == LIFE_HELD) { l.step = LIFE_DEAD; l.at = now; }
    if (l.step == LIFE_ELIMINATED) return true;
    if (l.step == LIFE_ALIVE)
    {
        int st = ActionId(bot);
        if (st != STATE_DEATH && st != STATE_GHOST && st != STATE_DESTRUCTION) return false;
        EndSwing(i, bot);
        g_botNav[i] = BotNavState();
        g_move[i] = Move();
        g_spawnRun[i].actor = 0;
        g_sense[i].noiseGoal = false;
        g_sense[i].lookEnd = 0;
        g_sense[i].heat = 0.0f;
        g_gun[i].ammoSeen = g_gun[i].ammoSet = g_gun[i].dry = 0;
        g_gun[i].reloadAt = 0;
        g_gun[i].lobAt = 0;
        g_place[i].step = PLACE_NONE;
        if (ClientRoomRule() == S4_RULE_CHASER)
        {
            // Elimination round: no respawn until the next round
            l.step = LIFE_ELIMINATED;
            BOT_LOG("bot %p eliminated (state %d)", bot, st);
            return true;
        }
        l.step = LIFE_DEAD;
        l.at = now + g_respawnMs;
        float dp[3] = { 0, 0, 0 };
        GetPos(bot, dp);
        // Every death teaches the spot (fight or fall)
        if (dp[0] || dp[1] || dp[2]) NavNoteDanger({ dp[0], dp[1], dp[2] }, now);
        BOT_LOG("bot %p died (state %d) at (%.0f, %.0f, %.0f), respawn in %u ms", bot, st, dp[0], dp[1], dp[2], g_respawnMs);
        return true;
    }
    // Counting down to the match result: the dead actor stays so the result board lists the bot
    if (g_resultIn) return true;
    if (Due(now, l.at) && !RespawnFresh(i, bot, now)) l.at = now + 1000;
    return true;
}

// Actors that are up and can be hit
bool CanBeHit(void* actor)
{
    int st = ActionId(actor);
    return st >= 0 && st != STATE_DEATH && st != STATE_GHOST && st != STATE_DESTRUCTION && st != STATE_RESPAWN;
}

struct Fighter { void* actor; float pos[3]; uint32_t key; bool up; };
static const int MAX_REMOTE = 16;
static const int MAX_FIGHTERS = MAX_BOTS + 1 + MAX_REMOTE;
void* g_target[MAX_BOTS];
static const float SEPARATION = 90.0f;
static const float HUMAN_PULL = 0.6f;

static const float SIGHT_RANGE = 6000.0f;   // furthest a bot spots anyone
static const float AWARE_RANGE = 300.0f;    // this close a bot notices enemies behind it
static const float VIEW_COS = 0.2f;         // field of view of about 155 degrees
static const float SIDE_COS = -0.2f;        // wider side vision for enemies at mid range
static const float SIDE_RANGE = 2200.0f;
static const float GLANCE_RANGE = 3000.0f;  // now and then a bot looks around and notices enemies this close anywhere
static const int GLANCE_CHANCE = 15;        // percent of looks that are glances around
static const int SPOT_CHECKS = 8;           // most sight lines tested per look
static const DWORD KEEP_SEEN_MS = 2000;     // an enemy seen this recently is noticed in any direction
static const DWORD HIT_NOTICE_MS = 1500;
static const DWORD ALERT_MS = 1500;         // an enemy that attacked close by is noticed in any direction this long
static const DWORD MEMORY_MS = 7000;        // longest a bot follows an enemy it lost sight of
static const DWORD INVESTIGATE_MS = 9000;   // longest a bot walks to a noise or fight it heard
static const float MELEE_NOISE = 500.0f;    // how far melee attacks are heard
static const float GUN_NOISE = 1400.0f;     // how far shots are heard
static const float BATTLE_RANGE = 2500.0f;  // fights this close draw bots in
static const float BATTLE_HEAT = 9.0f;      // attacks heard in the last few seconds that make a fight
static const float LEAD_TIME = 0.5f;
static const float LEAD_MAX = 300.0f;

// Fighter of another team; in free for all rooms everyone else counts
static bool IsEnemy(const Fighter* f, int self, int j, bool ffa)
{
    if (j == self || !f[j].actor) return false;
    return ffa || (f[j].key != 0xFF && f[j].key != f[self].key);
}

// Clear line from the bot's eyes to the enemy's chest, or to its head over low cover
static bool Spotted(const float* from, const float* to)
{
    if (Visible(from, to)) return true;
    float head[3] = { to[0], to[1] + HEAD_HEIGHT - CHEST_HEIGHT, to[2] };
    return Visible(from, head);
}

static uint32_t ActorLo(void* actor)
{
    uint32_t lo = 0;
    api->ReadMemory((char*)actor + OFF_ACTOR_ID_LO, &lo, 4);
    return lo;
}

// Teamplay in team rooms other than Chaser: calls for help, joining a teammate's fight, getting away
// when hurt and following players or teammates for a while
static bool g_teamPlay;
static int g_teamNotes;
static int g_fightWith[MAX_FIGHTERS];       // the fighter each one fights right now, -1 for none
static const float FOCUS_RANGE = 2500.0f;   // teammates' fights this close draw a bot's aim
static const float FOCUS_PULL = 0.55f;      // enemies a teammate fights count as this much nearer
static const float FOCUS_CHANCE = 0.6f;     // share of moments a bot minds its teammates' fights
static const DWORD HURT_BUSY_MS = 1500;     // a bot hit this recently looks after itself
static const float HELP_RANGE = 2500.0f;    // teammates this close hear a call for help
static const float HELP_HP = 0.5f;
static const float ESCAPE_HP = 0.4f;
static const float STICK_HP = 0.6f;
static const float FOLLOW_RANGE = 1500.0f;
static const float FOLLOW_LOSE = 4000.0f;

// Captain rooms: every player starts a round as captain and loses it on the first death
static const int MAX_CAPTAINS = 32;
static const float CAPTAIN_PULL = 0.5f;     // enemy captains count as this much nearer
struct Captain { uint32_t lo; bool seenUp; };
static Captain g_captains[MAX_CAPTAINS];
static int g_captainCount;

static bool IsCaptain(void* actor)
{
    if (!g_captainCount || !actor) return false;
    uint32_t lo = ActorLo(actor);
    for (int k = 0; k < g_captainCount; k++) if (g_captains[k].lo == lo) return true;
    return false;
}

// A captain seen alive and then down has died and is a captain no more
float ActorHp(void* actor);
static float ActorFloat(void* actor, int off, float fail);
static void WatchCaptains(const Fighter* f, int n)
{
    if (!g_captainCount) return;
    for (int j = 0; j < n; j++)
    {
        if (!f[j].actor) continue;
        uint32_t lo = ActorLo(f[j].actor);
        for (int k = 0; k < g_captainCount; k++)
        {
            if (g_captains[k].lo != lo) continue;
            if (f[j].up) g_captains[k].seenUp = true;
            else if (g_captains[k].seenUp && (ActorHp(f[j].actor) <= 0.0f || ActionId(f[j].actor) == STATE_DEATH))
            {
                BOT_LOG("captain %08X down", lo);
                g_captains[k] = g_captains[--g_captainCount];
            }
            break;
        }
    }
}

// Teammates of the bot close by fighting enemy j
static int Backed(int i, const Fighter* f, int n, int j)
{
    if (!g_teamPlay || f[i].key == 0xFF) return 0;
    int count = 0;
    for (int k = 0; k < n; k++)
    {
        if (k == i || g_fightWith[k] != j || f[k].key != f[i].key) continue;
        float dx = f[k].pos[0] - f[i].pos[0], dz = f[k].pos[2] - f[i].pos[2];
        if (dx * dx + dz * dz < FOCUS_RANGE * FOCUS_RANGE) count++;
    }
    return count;
}

// Team-shared last sighting per enemy (pos + velocity), expires quickly
struct EnemyMemory { uint32_t lo; uint8_t team; bool valid; float pos[3]; float vel[2]; DWORD seenAt; };
static const int MEMORY_SLOTS = 32;
static EnemyMemory g_enemyMemory[MEMORY_SLOTS];
static int g_memoryNext;

static void RememberSighting(int i, const Fighter* f, int seen, const float* pos, const float* vel, DWORD now, bool ffa)
{
    if (ffa) return;   // no team to share it with
    uint32_t lo = ActorLo(f[seen].actor);
    if (!lo) return;
    EnemyMemory* slot = 0;
    for (int k = 0; k < MEMORY_SLOTS && !slot; k++)
        if (g_enemyMemory[k].valid && g_enemyMemory[k].lo == lo && g_enemyMemory[k].team == (uint8_t)f[i].key)
            slot = &g_enemyMemory[k];
    if (!slot)
    {
        slot = &g_enemyMemory[g_memoryNext++ % MEMORY_SLOTS];
        *slot = EnemyMemory();
        slot->lo = lo;
        slot->team = (uint8_t)f[i].key;
        slot->valid = true;
    }
    memcpy(slot->pos, pos, 12);
    // Seen mid-jump: kept at the floor below, where teammates can walk to
    const NavMesh* mesh = MapNavGet();
    if (mesh && mesh->NodeCount() > 0)
    {
        int node = mesh->Nearest({ pos[0], pos[1], pos[2] });
        if (node >= 0)
        {
            const Vec3& v = mesh->Node(node);
            float dx = v.x - pos[0], dz = v.z - pos[2], dy = pos[1] - v.y;
            if (dx * dx + dz * dz < 200.0f * 200.0f && dy > 0.0f && dy < 600.0f) slot->pos[1] = v.y;
        }
    }
    slot->vel[0] = vel[0];
    slot->vel[1] = vel[1];
    slot->seenAt = now;
}

// How far off a team sighting a bot holding a gun stops: long range guns keep their distance, others
// stop a little short so a group heading there doesn't pile up on one spot
static const float SIGHTING_SNIPE_KEEP = 1400.0f;
static const float SIGHTING_GUN_KEEP = 350.0f;

// Only teammates in the same part of the map go look: always considered up to NEAR, less likely and
// fewer of them the further out, none past FAR
static const float SIGHTING_NEAR = 600.0f;
static const float SIGHTING_FAR = 1200.0f;
static const float SIGHTING_HEIGHT = 500.0f;
static const float SIGHTING_CHANCE_NEAR = 0.7f;
static const float SIGHTING_CHANCE_FAR = 0.15f;
static const int SIGHTING_MAX_FOLLOW = 2;
static const float SIGHTING_SWITCH = 0.5f;   // another sighting must be this much nearer to turn off for it

struct SightFollow { uint32_t lo; uint8_t team; DWORD at; uint32_t skipLo; DWORD skipUntil; };
static SightFollow g_sightFollow[MAX_BOTS];

static int SightFollowers(int i, uint32_t lo, uint8_t team, DWORD now)
{
    int count = 0;
    for (int k = 0; k < MAX_BOTS; k++)
        if (k != i && g_sightFollow[k].lo == lo && g_sightFollow[k].team == team && now - g_sightFollow[k].at < 1000)
            count++;
    return count;
}

// Last fresh team sighting to act on; false in FFA
static bool SharedGoal(int i, const Fighter* f, DWORD now, bool ffa, float keep, Vec3& goal)
{
    if (ffa || i < 0 || i >= MAX_BOTS) return false;
    SightFollow& sf = g_sightFollow[i];
    uint8_t team = (uint8_t)f[i].key;
    const EnemyMemory* best = 0;
    const EnemyMemory* held = 0;
    float bestScore = 1e30f, bestD = 0.0f, heldD = 0.0f;
    for (const EnemyMemory& m : g_enemyMemory)
    {
        if (!m.valid || m.team != team || now - m.seenAt > 5000) continue;
        float dx = m.pos[0] - f[i].pos[0], dz = m.pos[2] - f[i].pos[2];
        float d = sqrtf(dx * dx + dz * dz);
        bool mine = sf.lo == m.lo && sf.team == team && now - sf.at < 1000;
        // A bot already on its way keeps going a bit past the usual range
        float reach = mine ? SIGHTING_FAR + 200.0f : SIGHTING_FAR;
        if (d > reach || fabsf(m.pos[1] - f[i].pos[1]) > SIGHTING_HEIGHT) continue;
        if (!mine && m.lo == sf.skipLo && !Due(now, sf.skipUntil)) continue;
        if (mine) { held = &m; heldD = d; }
        float score = d + (float)(now - m.seenAt) * 0.2f - (mine ? 400.0f : 0.0f);
        if (score < bestScore) { bestScore = score; best = &m; bestD = d; }
    }
    if (!best) return false;
    // Keeps after the enemy it set out for, unless another turns up far closer, so it doesn't turn back and forth
    if (held && best != held && bestD > heldD * SIGHTING_SWITCH) { best = held; bestD = heldD; }
    bool joined = sf.lo == best->lo && sf.team == team && now - sf.at < 1000;
    if (!joined)
    {
        float t = bestD <= SIGHTING_NEAR ? 0.0f : (bestD - SIGHTING_NEAR) / (SIGHTING_FAR - SIGHTING_NEAR);
        int cap = SIGHTING_MAX_FOLLOW - (int)(t * SIGHTING_MAX_FOLLOW);
        if (cap < 1) cap = 1;
        float chance = SIGHTING_CHANCE_NEAR + (SIGHTING_CHANCE_FAR - SIGHTING_CHANCE_NEAR) * t;
        if (SightFollowers(i, best->lo, team, now) >= cap || (float)(Rand() % 1000) >= chance * 1000.0f)
        {
            // Passed on this one; asks again a while later
            sf.skipLo = best->lo;
            sf.skipUntil = now + 3000 + Rand() % 2000;
            return false;
        }
        BOT_LOG("bot %p follows the team sighting of %u at %.0f %.0f %.0f (%.0f away)", f[i].actor, best->lo,
                best->pos[0], best->pos[1], best->pos[2], bestD);
    }
    sf.lo = best->lo;
    sf.team = team;
    sf.at = now;
    float ox = best->pos[0] - f[i].pos[0], oz = best->pos[2] - f[i].pos[2];
    float od = sqrtf(ox * ox + oz * oz);
    if (keep > 0.0f && od < keep + 150.0f) return false;
    const float lead = 0.4f;
    if (keep > 0.0f)
    {
        float s = (od - keep) / od;
        goal = { f[i].pos[0] + ox * s, best->pos[1], f[i].pos[2] + oz * s };
        return true;
    }
    goal = { best->pos[0] + best->vel[0] * lead, best->pos[1], best->pos[2] + best->vel[1] * lead };
    return true;
}

// The enemy the bot sees: one close by, in its field of view, watched a moment ago, that just hit it or
// attacked close by, with a clear line from its eyes. Players count as nearer than bots at the same distance.
// Looked for a few times a second.
static int Perceive(int i, const Fighter* f, int n, bool ffa, DWORD now)
{
    Sense& s = g_sense[i];
    const float* bp = f[i].pos;
    int cur = -1;
    for (int j = 0; j < n; j++) if (f[j].actor && f[j].actor == g_target[i]) cur = j;
    if (g_target[i] && (cur < 0 || !f[cur].up)) { g_target[i] = 0; s.visible = false; cur = -1; }
    if (!Due(now, s.checkAt))
    {
        if (!s.visible || cur < 0) return -1;
        memcpy(s.pos, f[cur].pos, 12);
        s.seenAt = now;
        return cur;
    }
    s.checkAt = now + 200 + Rand() % 60;

    float face[3] = { 0, 0, 0 };
    bool facing = AimFlat(i, now, face);
    if (!facing && g_aim[i].hasWalk) { memcpy(face, g_aim[i].walk, 12); facing = true; }
    bool hit = s.hitAt && now - s.hitAt < HIT_NOTICE_MS;
    bool alerted = s.alertAt && now - s.alertAt < ALERT_MS;

    // In team rooms a bot not under fire now and then sides with its teammates' fights, more so with
    // the enemy a teammate called for help against
    Team& tm = g_team[i];
    if (g_teamPlay && Due(now, tm.mindRollAt))
    {
        tm.mindRollAt = now + 1500 + Rand() % 1000;
        tm.mindUntil = Chance(FOCUS_CHANCE) ? tm.mindRollAt : 0;
    }
    bool calm = !g_move[i].hurtAt || now - g_move[i].hurtAt >= HURT_BUSY_MS;
    bool minded = g_teamPlay && calm && tm.mindUntil && !Due(now, tm.mindUntil);
    bool foeKnown = g_teamPlay && tm.foeLo && !Due(now, tm.foeUntil);

    // Every enemy in range, nearest first, the watched one counts as nearer
    int cand[MAX_FIGHTERS], nc = 0, hitter = -1, alerter = -1, foe = -1;
    float cost[MAX_FIGHTERS];
    for (int j = 0; j < n && nc < MAX_FIGHTERS; j++)
    {
        if (!f[j].up || !IsEnemy(f, i, j, ffa)) continue;
        if (hit && hitter < 0 && ActorLo(f[j].actor) == s.hitLo) hitter = j;
        if (alerted && alerter < 0 && ActorLo(f[j].actor) == s.alertLo) alerter = j;
        if (foeKnown && foe < 0 && ActorLo(f[j].actor) == tm.foeLo) foe = j;
        float dx = f[j].pos[0] - bp[0], dy = fabsf(f[j].pos[1] - bp[1]), dz = f[j].pos[2] - bp[2];
        float d = sqrtf(dx * dx + dz * dz);
        if (d + dy > SIGHT_RANGE) continue;
        float c = (d + dy) * (j >= MAX_BOTS ? HUMAN_PULL : 1.0f);
        if (j == cur) c *= 0.7f;
        // Finish a wounded enemy first: the less HP it has, the cheaper it gets
        float hp = ActorHp(f[j].actor), maxHp = ActorFloat(f[j].actor, 0x9C, 0.0f);
        if (hp > 0.0f && maxHp > 0.0f && hp < maxHp) c *= 0.6f + 0.4f * (hp / maxHp);
        if (IsCaptain(f[j].actor)) c *= CAPTAIN_PULL;
        if (calm && j == foe) c *= FOCUS_PULL;
        else if (minded && Backed(i, f, n, j)) c *= FOCUS_PULL;
        int at = nc++;
        while (at > 0 && cost[at - 1] > c)
        {
            cand[at] = cand[at - 1];
            cost[at] = cost[at - 1];
            at--;
        }
        cand[at] = j;
        cost[at] = c;
    }

    // Looks for the nearest one it can see, up to a few sight checks per look
    int seen = -1, looks = 0;
    bool glance = (int)(Rand() % 100) < GLANCE_CHANCE;
    for (int k = 0; k < nc && seen < 0 && looks < SPOT_CHECKS; k++)
    {
        int j = cand[k];
        float dx = f[j].pos[0] - bp[0], dy = fabsf(f[j].pos[1] - bp[1]), dz = f[j].pos[2] - bp[2];
        float d = sqrtf(dx * dx + dz * dz);
        bool notice = !facing || d + dy < AWARE_RANGE || j == hitter || j == alerter ||
                      (j == foe && d + dy < HELP_RANGE) ||
                      (glance && d + dy < GLANCE_RANGE) ||
                      (j == cur && now - s.seenAt < KEEP_SEEN_MS) ||
                      (d > 1.0f && (dx * face[0] + dz * face[2]) / d >= (d < SIDE_RANGE ? SIDE_COS : VIEW_COS));
        if (!notice) continue;
        looks++;
        if (Spotted(bp, f[j].pos)) seen = j;
    }
    if (seen < 0 && hitter >= 0 && Spotted(bp, f[hitter].pos)) seen = hitter;
    if (seen < 0 && alerter >= 0 && Spotted(bp, f[alerter].pos)) seen = alerter;

    if (seen < 0)
    {
        s.visible = false;
        // Hit by someone out of sight: heads to where the hit came from
        if (hitter >= 0 && !g_target[i])
        {
            g_target[i] = f[hitter].actor;
            memcpy(s.pos, f[hitter].pos, 12);
            s.vel[0] = s.vel[1] = 0.0f;
            s.seenAt = now;
        }
        if (hit) s.hitAt = 0;
        return -1;
    }

    // Which way the enemy moves, from where it was at the last look
    const float* p = f[seen].pos;
    if (!s.visible && (!s.seenAt || now - s.seenAt > KEEP_SEEN_MS))
    {
        // Caught unaware it turns first and fights a moment later, sooner when it was hit or heard the enemy
        float dx = p[0] - bp[0], dz = p[2] - bp[2];
        bool close = dx * dx + dz * dz < AWARE_RANGE * AWARE_RANGE * 4.0f;
        s.reactAt = now + (hit || alerted ? 45 + Rand() % 75 : close ? 90 + Rand() % 100 : 150 + Rand() % 150);
    }
    s.noiseGoal = false;
    s.lookEnd = 0;
    if (seen != cur || !s.visible) s.vel[0] = s.vel[1] = 0.0f;
    else if (s.sampleAt && now != s.sampleAt)
    {
        float dt = (now - s.sampleAt) / 1000.0f;
        s.vel[0] = s.vel[0] * 0.5f + (p[0] - s.sample[0]) / dt * 0.5f;
        s.vel[1] = s.vel[1] * 0.5f + (p[2] - s.sample[2]) / dt * 0.5f;
    }
    memcpy(s.sample, p, 12);
    s.sampleAt = now;
    memcpy(s.pos, p, 12);
    s.seenAt = now;
    s.visible = true;
    g_target[i] = f[seen].actor;
    RememberSighting(i, f, seen, p, s.vel, now, ffa);
    BrainContact(g_brain[i], now);
    return seen;
}

static bool SameGoal(const Vec3& a, const Vec3& b)
{
    return fabsf(a.x - b.x) < 1.0f && fabsf(a.y - b.y) < 1.0f && fabsf(a.z - b.z) < 1.0f;
}

// Follows an enemy the bot lost sight of to where it was last seen, a little further along the way it went.
// False once it got there or gave up; the bot then roams on that way.
static bool MemoryGoal(int i, const float* bp, DWORD now, Vec3& goal)
{
    Sense& s = g_sense[i];
    if (!g_target[i] || s.visible) return false;
    float lx = s.vel[0] * LEAD_TIME, lz = s.vel[1] * LEAD_TIME;
    float ll = sqrtf(lx * lx + lz * lz);
    if (!_finite(ll)) lx = lz = ll = 0.0f;
    if (ll > LEAD_MAX) { lx *= LEAD_MAX / ll; lz *= LEAD_MAX / ll; }
    goal = { s.pos[0] + lx, s.pos[1], s.pos[2] + lz };
    const Walked& w = g_walked[i];
    bool walked = w.set && SameGoal(w.goal, goal) && (w.atGoal || w.unreachable);
    float dx = goal.x - bp[0], dz = goal.z - bp[2];
    bool there = sqrtf(dx * dx + dz * dz) < 150.0f && fabsf(goal.y - bp[1]) < 250.0f;
    if (!there && !walked && now - s.seenAt < MEMORY_MS) return true;
    float dir[2] = { s.vel[0], s.vel[1] };
    if (dir[0] * dir[0] + dir[1] * dir[1] < 50.0f * 50.0f) { dir[0] = s.pos[0] - bp[0]; dir[1] = s.pos[2] - bp[2]; }
    // Looks around where the enemy was lost before searching on
    StartLook(i, dir, now, 1600 + Rand() % 1000);
    BrainLost(g_brain[i], dir, now);
    g_target[i] = 0;
    return false;
}

// Goes to see a noise or fight it heard, looks around once there and searches on that way
static bool NoiseGoal(int i, const float* bp, DWORD now, Vec3& goal)
{
    Sense& s = g_sense[i];
    if (!s.noiseGoal) return false;
    goal = { s.noise[0], s.noise[1], s.noise[2] };
    const Walked& w = g_walked[i];
    bool walked = w.set && SameGoal(w.goal, goal) && (w.atGoal || w.unreachable);
    float dx = goal.x - bp[0], dz = goal.z - bp[2];
    bool there = sqrtf(dx * dx + dz * dz) < 200.0f && fabsf(goal.y - bp[1]) < 250.0f;
    if (!there && !walked && now - s.noiseAt < INVESTIGATE_MS) return true;
    s.noiseGoal = false;
    float dir[2] = { dx, dz };
    if (there || walked) StartLook(i, dir, now, 1800 + Rand() % 1200);
    if (dir[0] * dir[0] + dir[1] * dir[1] < 50.0f * 50.0f && g_aim[i].hasWalk) { dir[0] = g_aim[i].walk[0]; dir[1] = g_aim[i].walk[2]; }
    BrainLost(g_brain[i], dir, now);
    return false;
}

// Stands and turns to one side, the other and over the shoulder while a look around lasts
static bool LookAround(int i, void* bot, DWORD now, bool& ok)
{
    Sense& s = g_sense[i];
    if (!s.lookEnd) return false;
    if (Due(now, s.lookEnd)) { s.lookEnd = 0; return false; }
    static const float SWEEP[] = { 0.0f, 1.3f, -1.3f, 2.6f };
    int step = (now - s.lookAt) / 650 % 4;
    float want = s.lookBase + SWEEP[step] * s.lookSide;
    float turn = want - s.lookYaw;
    while (turn > 3.14159265f) turn -= 6.28318531f;
    while (turn < -3.14159265f) turn += 6.28318531f;
    DWORD dt = now - s.lookTick;
    float most = (dt > 100 ? 100 : dt) * 0.006f;
    s.lookYaw += turn > most ? most : turn < -most ? -most : turn;
    s.lookTick = now;
    BotNavState& nav = g_botNav[i];
    if (nav.walking)
    {
        float zero[3] = { 0, 0, 0 };
        ok = SendInput(bot, INPUT_STOP, zero);
        nav.walking = false;
    }
    float d[3] = { cosf(s.lookYaw), 0.0f, sinf(s.lookYaw) };
    if (ok) FaceDir(bot, d);
    return true;
}

// Changes of where bots go, a limited number of times per map
static int g_brainNotes;

// How far apart bots keep while roaming: free for all widest, Gun Game a little less, team fights a bit
static const float SPREAD_FFA = 1.0f;
static const float SPREAD_GG = 0.75f;
static const float SPREAD_TEAM = 0.45f;

static float RoomSpread()
{
    if (g_ggOn) return SPREAD_GG;
    uint32_t rule = ClientRoomRule();
    if (rule == S4_RULE_BATTLE_ROYAL) return SPREAD_FFA;
    if (rule == S4_RULE_DEATHMATCH || rule == S4_RULE_CAPTAIN || rule == S4_RULE_TOUCHDOWN) return SPREAD_TEAM;
    return 0.0f;
}

static bool BrainGoalFor(int i, const Fighter* f, int n, bool ffa, const NavMesh* mesh, DWORD now, Vec3& goal)
{
    BrainOther o[MAX_BOTS + 1 + 16];
    int count = 0;
    for (int j = 0; j < n && count < MAX_BOTS + 1 + 16; j++)
    {
        if (j == i || !f[j].actor || !f[j].up) continue;
        o[count].pos = { f[j].pos[0], f[j].pos[1], f[j].pos[2] };
        o[count].enemy = IsEnemy(f, i, j, ffa);
        o[count].human = j >= MAX_BOTS;
        o[count].hasGoal = j < MAX_BOTS && g_bots[j] && g_brain[j].hasGoal && g_brain[j].mode != BRAIN_HUNT;
        o[count].goal = o[count].hasGoal ? g_brain[j].goal : o[count].pos;
        count++;
    }
    BrainState& b = g_brain[i];
    const Walked& w = g_walked[i];
    bool same = w.set && b.hasGoal && SameGoal(w.goal, b.goal);
    int mode = b.mode;
    const char* why = b.why;
    const float* bp = f[i].pos;
    BrainSetSpread(RoomSpread());
    BrainSetTeam(g_teamPlay && f[i].key < 8 ? (int)f[i].key : -1);
    bool ok = BrainGoal(b, mesh, { bp[0], bp[1], bp[2] }, o, count, same && w.atGoal, same && w.unreachable, now, goal);
    if ((b.mode != mode || b.why != why) && g_brainNotes < 150)
    {
        g_brainNotes++;
        BOT_LOG("bot %p goes %s: %s", g_bots[i], BrainModeName(b.mode), b.why);
    }
    return ok;
}

// Touchdown: go for the ball, and once this bot holds it, run for the other team's net
static bool TouchdownGoal(int i, const Fighter* f, DWORD now, Vec3& goal)
{
    if (ClientRoomRule() != S4_RULE_TOUCHDOWN || !f[i].actor) return false;
    float bp[3];
    uint64_t holder = 0;
    if (!BallState(bp, &holder)) return false;
    uint32_t lo = 0, hi = 0;
    __try
    {
        lo = *(uint32_t*)((char*)f[i].actor + OFF_ACTOR_ID_LO);
        hi = *(uint32_t*)((char*)f[i].actor + OFF_ACTOR_ID_HI);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { lo = hi = 0; }
    // Compare low id only: unique, while the high word differs per client
    bool holding = holder && (uint32_t)holder == lo;
    static DWORD tdAt[MAX_BOTS];
    if (now - tdAt[i] > 3000)
    {
        tdAt[i] = now;
        Vec3 n1 = {}, n2 = {};
        bool h1 = MapNavNet(1, n1), h2 = MapNavNet(2, n2);
        BOT_LOG("TD bot %p team %u role %d me %u/%u ball %.0f %.0f %.0f holder %u | net1 %d(%.0f,%.0f) net2 %d(%.0f,%.0f)",
                f[i].actor, f[i].key, RoleOf(i), lo, hi, bp[0], bp[1], bp[2], (uint32_t)holder,
                h1, n1.x, n1.z, h2, n2.x, n2.z);
    }
    if (holding && f[i].key >= 1 && f[i].key <= 2)
    {
        Vec3 net;
        if (MapNavNet(3 - f[i].key, net)) { goal = net; return true; }
    }
    // Roles spread bots out: 4 nearest take the ball, others guard or push up
    float myd = (bp[0] - f[i].pos[0]) * (bp[0] - f[i].pos[0]) + (bp[2] - f[i].pos[2]) * (bp[2] - f[i].pos[2]);
    int closer = 0;
    for (int j = 0; j < MAX_BOTS; j++)
    {
        if (j == i || !g_bots[j] || !f[j].actor) continue;
        float d = (bp[0] - f[j].pos[0]) * (bp[0] - f[j].pos[0]) + (bp[2] - f[j].pos[2]) * (bp[2] - f[j].pos[2]);
        if (d < myd) closer++;
    }
    int role = RoleOf(i);
    Vec3 own, enemy;
    bool hasOwn = f[i].key >= 1 && f[i].key <= 2 && MapNavNet(f[i].key, own);
    bool hasEnemy = f[i].key >= 1 && f[i].key <= 2 && MapNavNet(3 - f[i].key, enemy);

    // Defenders hold the middle between the ball and their own net
    if (role == ROLE_DEFEND && hasOwn)
    {
        goal = { (bp[0] + own.x) * 0.5f, bp[1], (bp[2] + own.z) * 0.5f };
        return true;
    }
    // Support goes with the ball and escorts it forward
    if (role == ROLE_SUPPORT)
    {
        if (closer < 6) { goal = { bp[0], bp[1], bp[2] }; return true; }
        if (hasEnemy) { goal = { (bp[0] + enemy.x) * 0.5f, bp[1], (bp[2] + enemy.z) * 0.5f }; return true; }
    }
    // Attackers take the ball when they are among the nearest, else push up
    if (role == ROLE_ATTACK && closer < 4) { goal = { bp[0], bp[1], bp[2] }; return true; }
    if (hasEnemy) { goal = { (bp[0] + enemy.x) * 0.5f, bp[1], (bp[2] + enemy.z) * 0.5f }; return true; }
    goal = { bp[0], bp[1], bp[2] };
    return true;
}

// This bot's actor holds the Touchdown ball right now
static bool TouchdownCarrying(void* actor)
{
    if (!actor) return false;
    uint32_t lo = 0, hi = 0;
    __try
    {
        lo = *(uint32_t*)((char*)actor + OFF_ACTOR_ID_LO);
        hi = *(uint32_t*)((char*)actor + OFF_ACTOR_ID_HI);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    float bp[3];
    uint64_t holder = 0;
    if (!BallState(bp, &holder)) return false;
    return holder && (uint32_t)holder == lo && (uint32_t)(holder >> 32) == hi;
}

// Fighter index holding the ball (-1 if free); compares low id only
static int TouchdownHolder(const Fighter* f, int n, uint64_t holder)
{
    if (!holder) return -1;
    const uint32_t lo = (uint32_t)holder;
    for (int j = 0; j < n; j++)
    {
        if (!f[j].actor) continue;
        uint32_t alo = 0;
        __try { alo = *(uint32_t*)((char*)f[j].actor + OFF_ACTOR_ID_LO); }
        __except (EXCEPTION_EXECUTE_HANDLER) { continue; }
        if (alo == lo) return j;
    }
    return -1;
}

// Where bots get held up by walls, a limited number of times per bot each round
static int g_navNotes[MAX_BOTS];
static void NoteNav(int i, void* bot, const float* p, const BotNavState& nav, const NavSteer& s)
{
    if (s.leftOut)
    {
        const Vec3& to = nav.next < nav.path.size() ? nav.path[nav.next].pos : nav.goalPos;
        BOT_LOG("bots leave the stretch to %.0f %.0f %.0f out of their paths for a while", to.x, to.y, to.z);
    }
    if (s.launched && nav.flyPad >= 0)
        BOT_LOG("bot %p launched by jump pad %d off its path at %.0f %.0f %.0f, going with it", bot, nav.flyPad, p[0], p[1], p[2]);
    else if (s.launched && nav.next < nav.path.size())
    {
        const Vec3& to = nav.path[nav.next].pos;
        BOT_LOG("bot %p launched by jump pad %d at %.0f %.0f %.0f, heading for %.0f %.0f %.0f", bot, nav.path[nav.next].pad, p[0], p[1], p[2], to.x, to.y, to.z);
    }
    if (s.landed) BOT_LOG("bot %p came down from a jump pad at %.0f %.0f %.0f", bot, p[0], p[1], p[2]);
    if ((!s.escaped && !s.gaveUp && !s.sidestep && !s.spun) || g_navNotes[i] >= 40) return;
    g_navNotes[i]++;
    Vec3 w = nav.next < nav.path.size() ? nav.path[nav.next].pos : nav.goalPos;
    int type = nav.next < nav.path.size() ? nav.path[nav.next].type : -1;
    BOT_LOG("bot %p held up at %.0f %.0f %.0f (state %d), %s; waypoint %u/%u at %.0f %.0f %.0f type %d, goal %.0f %.0f %.0f%s, move %.2f %.2f, stuck %d",
            bot, p[0], p[1], p[2], ActionId(bot),
            s.spun ? "kept turning on the spot, walking away and routing anew" : s.gaveUp ? "routing around that stretch" :
            s.sidestep ? "barely moved, walking sideways" : "stepping aside",
            (unsigned)nav.next, (unsigned)nav.path.size(), w.x, w.y, w.z, type, nav.goalPos.x, nav.goalPos.y, nav.goalPos.z,
            nav.complete ? "" : " (path falls short)", s.dir[0], s.dir[2], nav.stuckCount);
}

// Steers the move direction away from fighters standing too close, so bots don't pile up
static void Separate(int self, const Fighter* f, int n, float* dir)
{
    float px = 0, pz = 0;
    for (int j = 0; j < n; j++)
    {
        if (j == self || !f[j].actor) continue;
        float dx = f[self].pos[0] - f[j].pos[0], dz = f[self].pos[2] - f[j].pos[2];
        float d = sqrtf(dx * dx + dz * dz);
        if (d >= SEPARATION || fabsf(f[self].pos[1] - f[j].pos[1]) > 200.0f) continue;
        if (d < 1.0f)
        {
            // Right on each other each pair keeps one way apart, opposite for the two
            int lo = self < j ? self : j, hi = self < j ? j : self;
            float a = (float)((lo * 7 + hi * 13) % 16) * 0.3927f + (self < j ? 0.0f : 3.14159265f);
            dx = cosf(a); dz = sinf(a); d = 1.0f;
        }
        float w = (SEPARATION - d) / SEPARATION;
        px += dx / d * w; pz += dz / d * w;
    }
    if (px == 0 && pz == 0) return;
    float x = dir[0] + px * 0.8f, z = dir[2] + pz * 0.8f;
    float len = sqrtf(x * x + z * z);
    if (!_finite(len) || len < 0.01f) return;
    dir[0] = x / len; dir[2] = z / len;
}

// Well below every floor of the map: falling out of it and not worth shooting at
static bool FellOut(const float* p)
{
    static const NavMesh* s_mesh;
    static int s_count;
    static float s_low;
    const NavMesh* mesh = MapNavGet();
    if (!mesh || mesh->NodeCount() <= 0) return false;
    if (mesh != s_mesh || mesh->NodeCount() != s_count)
    {
        s_mesh = mesh;
        s_count = mesh->NodeCount();
        s_low = mesh->Node(0).y;
        for (int k = 1; k < s_count; k++) if (mesh->Node(k).y < s_low) s_low = mesh->Node(k).y;
    }
    return p[1] < s_low - 300.0f;
}

// Bots fill slots 0..MAX_BOTS-1 so their index matches, the local player is slot MAX_BOTS (empty when
// not playing). On the room master's game the other players follow, the bots fight them too.
static int BuildFighters(void* local, Fighter* f)
{
    memset(f, 0, sizeof(Fighter) * MAX_FIGHTERS);
    for (int i = 0; i < MAX_BOTS; i++)
    {
        f[i].actor = g_bots[i];
        f[i].key = 0xFF;
        if (!g_bots[i]) continue;
        if (!GetPos(g_bots[i], f[i].pos))
        {
            // A broken position is put back at a spawn, the bot sits out this frame
            BOT_LOG("bot %p has no valid position, back to a spawn", g_bots[i]);
            memset(f[i].pos, 0, sizeof(f[i].pos));
            PlaceAtSpawn(g_bots[i]);
            StandStill(g_bots[i]);
            g_botNav[i] = BotNavState();
            float check[3];
            if (!GetPos(g_bots[i], check)) g_bots[i] = 0;
            f[i].actor = 0;
            continue;
        }
        f[i].key = TeamKeyOf(g_bots[i]);
        f[i].up = g_life[i].step == LIFE_ALIVE && CanBeHit(g_bots[i]) && ActorHp(g_bots[i]) > 0.0f && !FellOut(f[i].pos);
    }
    int n = MAX_BOTS;
    if (local && GetPos(local, f[n].pos))
    {
        f[n].actor = local;
        f[n].key = TeamKeyOf(local);
        f[n].up = CanBeHit(local) && ActorHp(local) > 0.0f && !FellOut(f[n].pos);
    }
    n++;
    if (!g_syncHost) return n;
    S4Player pl[MAX_REMOTE + MAX_BOTS + 1];
    int count = api->EnumPlayers(pl, MAX_REMOTE + MAX_BOTS + 1);
    for (int k = 0; k < count && n < MAX_FIGHTERS; k++)
    {
        void* a = pl[k].actor;
        if (!a || a == local || pl[k].isLocal || (uint32_t)pl[k].id >= BOT_ID_BASE || IsOwnedActor(a)) continue;
        if (!GetPos(a, f[n].pos)) continue;
        f[n].actor = a;
        f[n].key = TeamKeyOf(a);
        f[n].up = CanBeHit(a) && !FellOut(f[n].pos);
        n++;
    }
    return n;
}

// Attacks are told apart by the action the attacker is in: melee combos, or a weapon use with a sword held
static const int STATE_USE_WEAPON1 = 39;
static const int STATE_USE_WEAPON2 = 40;
static const int STATE_ATTACK_LAST = 51;
static int AttackKind(void* actor, int st)
{
    if (st < STATE_USE_WEAPON1 || st > STATE_ATTACK_LAST) return 0;
    if (st > STATE_USE_WEAPON2) return 1;
    uint32_t item = HeldItem(actor);
    return item && item / 10000 % 100 == 0 ? 1 : 2;
}

static int g_senseNotes;

// Bots hear attacks: an enemy attacking close by makes them turn to it, or go see where it was when out of
// sight. Many attacks a little further off make a fight they go to see.
struct Attacker { void* actor; int state; DWORD at; };
static Attacker g_attackers[MAX_FIGHTERS];
static DWORD g_heardAt;
static void HearAttacks(const Fighter* f, int n, bool ffa, DWORD now)
{
    float cool = g_heardAt ? expf(-(float)(now - g_heardAt) / 3000.0f) : 1.0f;
    g_heardAt = now;
    for (int i = 0; i < MAX_BOTS; i++) g_sense[i].heat *= cool;
    for (int j = 0; j < n; j++)
    {
        Attacker& a = g_attackers[j];
        if (a.actor != f[j].actor) { a.actor = f[j].actor; a.state = 0; a.at = 0; }
        if (!f[j].actor || !f[j].up) { a.state = 0; continue; }
        int st = ActionId(f[j].actor);
        int kind = AttackKind(f[j].actor, st);
        bool fresh = kind == 2 && st != a.state;
        bool loud = kind && (st != a.state || now - a.at >= 500);
        a.state = st;
        if (fresh && (j >= MAX_BOTS || !g_bots[j]) && IsBomber(HeldItem(f[j].actor)))
        {
            // A player's bomb: thought to land a little toward the nearest enemy of the thrower
            float dir[3] = { 0, 0, 0 }, best = 1200.0f * 1200.0f, dist = 0.0f;
            for (int k = 0; k < n; k++)
            {
                if (!f[k].up || !IsEnemy(f, j, k, ffa)) continue;
                float ex = f[k].pos[0] - f[j].pos[0], ez = f[k].pos[2] - f[j].pos[2];
                float d = ex * ex + ez * ez;
                if (d >= best || d < 1.0f) continue;
                best = d;
                dist = sqrtf(d);
                dir[0] = ex / dist; dir[2] = ez / dist;
            }
            AddBomb(f[j].pos, dir, dist * 0.7f, j, now);
        }
        if (!loud) continue;
        a.at = now;
        const float* p = f[j].pos;
        float radius = kind == 1 ? MELEE_NOISE : GUN_NOISE;
        for (int i = 0; i < MAX_BOTS; i++)
        {
            if (i == j || !g_bots[i] || !f[i].up) continue;
            Sense& s = g_sense[i];
            const float* bp = f[i].pos;
            float dx = p[0] - bp[0], dy = fabsf(p[1] - bp[1]), dz = p[2] - bp[2];
            float d = sqrtf(dx * dx + dz * dz) + dy;
            if (d < BATTLE_RANGE)
            {
                for (int c = 0; c < 3; c++) s.heatPos[c] = (s.heatPos[c] * s.heat + p[c]) / (s.heat + 1.0f);
                s.heat += 1.0f;
            }
            if (d >= radius || !IsEnemy(f, i, j, ffa)) continue;
            s.alertLo = ActorLo(f[j].actor);
            s.alertAt = now;
            s.checkAt = 0;
            if (s.visible || g_target[i]) continue;
            if (!s.noiseGoal && g_senseNotes < 150)
            {
                g_senseNotes++;
                BOT_LOG("bot %p heard %s %.0f away", g_bots[i], kind == 1 ? "a melee attack" : "shots", d);
            }
            memcpy(s.noise, p, 12);
            s.noiseAt = now;
            s.noiseGoal = true;
            s.lookEnd = 0;
        }
    }
}

// Who fights whom this frame: a bot the enemy it watches, a player attacking a moment ago the nearest
// enemy close by
static void NoteFights(const Fighter* f, int n, bool ffa, DWORD now)
{
    for (int k = 0; k < MAX_FIGHTERS; k++) g_fightWith[k] = -1;
    if (!g_teamPlay) return;
    for (int k = 0; k < n; k++)
    {
        if (!f[k].actor || !f[k].up) continue;
        if (k < MAX_BOTS)
        {
            if (!g_bots[k] || !g_target[k] || !g_sense[k].visible) continue;
            for (int j = 0; j < n; j++)
                if (f[j].actor == g_target[k]) { g_fightWith[k] = j; break; }
            continue;
        }
        const Attacker& a = g_attackers[k];
        if (a.actor != f[k].actor || !a.at || now - a.at > 900) continue;
        float bd = 1800.0f * 1800.0f;
        for (int j = 0; j < n; j++)
        {
            if (!f[j].up || !IsEnemy(f, k, j, ffa)) continue;
            float dx = f[j].pos[0] - f[k].pos[0], dz = f[j].pos[2] - f[k].pos[2];
            float d = dx * dx + dz * dz;
            if (d < bd) { bd = d; g_fightWith[k] = j; }
        }
    }
}

// A fight heard nearby: goes to see it, now and then
static void HearBattle(int i, const float* bp, DWORD now)
{
    Sense& s = g_sense[i];
    if (s.heat < BATTLE_HEAT || s.noiseGoal || g_target[i] || !Due(now, s.battleAt)) return;
    float dx = s.heatPos[0] - bp[0], dz = s.heatPos[2] - bp[2];
    s.heat = 0.0f;
    if (dx * dx + dz * dz < 400.0f * 400.0f) return;
    s.battleAt = now + 12000 + Rand() % 8000;
    memcpy(s.noise, s.heatPos, 12);
    s.noiseAt = now;
    s.noiseGoal = true;
    s.lookEnd = 0;
    if (g_senseNotes < 150)
    {
        g_senseNotes++;
        BOT_LOG("bot %p goes to see a fight %.0f away", g_bots[i], sqrtf(dx * dx + dz * dz));
    }
}

void MoveActor(void* actor, const float* p)
{
    __try { ((void (__fastcall*)(void*, void*, float, float, float))0x457370)(actor, 0, p[0], p[1], p[2]); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static const DWORD STACK_MS = 6000;
static const DWORD STEP_OFF_MS = 400;
static const DWORD DEAD_STALL_MS = 300;
static const float AIR_HEIGHT = 120.0f;

// Actor HP, read through the actor's own getter
float ActorHp(void* actor)
{
    __try { return (*(float (__fastcall***)(void*, void*))actor)[0x94 / 4](actor, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 1.0f; }
}

// Melee fighting: each style picks weighted moves from how close, high, hurt or busy the target is.
// Moves run several ticks of button input; some end in a follow-up when the attack lands close.
static const int STATE_FALL = 10;
static const int STATE_STUN = 13;
static const int STATE_COUNTER_HIT = 19;
static const int STATE_COUNTERATTACK = 51;
static const float LOW_HP = 35.0f;
// At this share of HP bots turn careful and now and then go all in for a while; under ALL_IN_HP_SHARE mostly all in
static const float GUARD_HP_SHARE = 0.6f;
static const float ALL_IN_HP_SHARE = 0.35f;
static float HpFrac(void* actor);
static const float CROWD_RANGE = 320.0f;
static const float GUARD_RANGE = 260.0f;
static const DWORD TWIN_SP_RETRY_MS = 9000;
static const DWORD TWIN_SP_REFILL_MS = 6000;
static const DWORD UNKNOWN_STYLE_MS = 10000;

// Close range for full attacks, gap range for gap closers, jump range for jump attacks
struct MeleeShape { float close, gap, jump; };
static const MeleeShape MELEE_SHAPE[MS_COUNT] =
{
    { 170.0f, 460.0f, 300.0f },   // unknown, never used directly
    { 170.0f, 460.0f, 300.0f },   // plasma sword
    { 170.0f, 420.0f, 380.0f },   // counter sword
    { 160.0f,   0.0f, 260.0f },   // bat
    { 180.0f, 480.0f, 260.0f },   // twin blade
    { 230.0f,   0.0f,   0.0f },   // vital shock
    { 150.0f, 330.0f, 220.0f },   // spy dagger
};
static const char* const STYLE_NAME[MS_COUNT] = { "unknown", "plasma", "counter", "bat", "twin", "vital", "spy" };
static const char* const MOVE_NAME[] = { "none", "tap", "combo", "heavy", "special", "charge", "spin", "jump attack", "held string" };

static int g_meleeNotes;

// What the bot sees of its target this tick
struct MeleeCtx
{
    void* target;
    float d, dy;
    int st, own, crowd;
    bool below, air, atk, stun, down, hurt, low, myLow, closing, fleeing;
    bool guard, rage;         // the bot is careful and knocks enemies away, or goes all in
};

static bool Attacking(int st) { return st >= STATE_USE_WEAPON1 && st <= STATE_ATTACK_LAST; }
static bool Hit(int st) { return st >= STATE_STUN && st <= 20; }
static bool Airborne(int st) { return st == STATE_AIRBORNE || st == STATE_FALL; }

// Index into weights, picked in proportion to them; -1 when all are zero
static int PickWeighted(const float* w, int count)
{
    float sum = 0.0f;
    for (int k = 0; k < count; k++) if (w[k] > 0.0f) sum += w[k];
    if (sum <= 0.0f) return -1;
    float r = (Rand() % 10000) / 10000.0f * sum;
    for (int k = 0; k < count; k++)
    {
        if (w[k] <= 0.0f) continue;
        if (r < w[k]) return k;
        r -= w[k];
    }
    return count - 1;
}

static void MeleeDir(const float* bp, const float* tp, float* d)
{
    float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
    float len = sqrtf(dx * dx + dz * dz);
    if (len < 1.0f) { d[0] = d[2] = 0.0f; d[1] = 0.0f; return; }
    d[0] = dx / len; d[1] = 0.0f; d[2] = dz / len;
}

static void BeginMove(int i, void* target, int move, int then, DWORD now)
{
    Melee& m = g_melee[i];
    m.move = move;
    m.then = then;
    m.step = 0;
    m.done = 0;
    m.start = now;
    m.at = now;
    m.target = target;
    m.seen = false;
    m.walk = m.jumpRelease = m.guard = false;
    m.taps = 1;
    m.hold = 0;
    m.end = now + 1500;
    m.startState = 0;
}

static void NoteMove(int i, const MeleeCtx& c)
{
    if (g_meleeNotes >= 200) return;
    g_meleeNotes++;
    Melee& m = g_melee[i];
    BOT_LOG("bot %p %s %s at %.0f, %.0f high (target state %d)", g_bots[i], STYLE_NAME[m.style], MOVE_NAME[m.move], c.d, c.dy, c.st);
}

static void Tap(int i, void* target, int taps, DWORD gap, DWORD now)
{
    BeginMove(i, target, MV_MASH, FU_NONE, now);
    Melee& m = g_melee[i];
    m.taps = taps;
    m.hold = gap;
    m.end = now + gap * taps + 900;
}

static void Heavy(int i, void* target, int then, DWORD now)
{
    // The bat's tap and hold play the same full strength swing, a tap lands it sooner
    if (g_melee[i].style == MS_BAT)
    {
        Tap(i, target, 1, 500, now);
        g_melee[i].then = then;
        return;
    }
    BeginMove(i, target, MV_HEAVY, then, now);
    g_melee[i].end = now + 1600;
}

static void Special(int i, void* target, int then, DWORD now)
{
    BeginMove(i, target, MV_RTAP, then, now);
    g_melee[i].end = now + 1700;
}

static void JumpAttack(int i, void* target, int then, DWORD now)
{
    BeginMove(i, target, MV_JUMP, then, now);
    g_melee[i].end = now + 1800;
}

static void Charge(int i, void* target, DWORD hold, bool walk, bool jumpRelease, bool guard, DWORD now)
{
    BeginMove(i, target, MV_RHOLD, FU_NONE, now);
    Melee& m = g_melee[i];
    m.hold = hold;
    m.walk = walk;
    m.jumpRelease = jumpRelease;
    m.guard = guard;
    m.end = now + hold + 1400;
}

// Plasma sword: weak slashes on the way in or at jumpers, heavy up close, the dash at mid or close range
// with a heavy after it when it ends close, jump attacks that stun into a heavy or a dash
static bool PlasmaMove(int i, const MeleeCtx& c, const MeleeShape& s, DWORD now)
{
    Melee& m = g_melee[i];
    enum { WEAK, HEAVY, DASH, JUMP, WALK };
    float w[5] = { 0, 0, 0, 0, 0 };
    if (c.d <= s.close)
    {
        w[WEAK] = 1.5f + (c.air ? 3.0f : 0.0f) + (c.fleeing ? 1.0f : 0.0f) + (c.rage ? 2.0f : 0.0f);
        w[HEAVY] = 3.0f + (c.stun ? 5.0f : 0.0f) + (c.low ? 1.0f : 0.0f) - (c.atk ? 1.5f : 0.0f) + (c.guard ? 3.0f : 0.0f) +
                   (c.rage ? 1.0f : 0.0f);
        w[DASH] = 2.5f * m.flair + (c.atk ? 1.0f : 0.0f) + (c.rage ? 1.5f : 0.0f);
        w[JUMP] = c.stun ? 0.0f : 1.4f * m.flair + (c.below ? 2.0f : 0.0f);
    }
    else if (c.d <= s.jump)
    {
        w[WEAK] = c.closing || c.air ? 2.5f : 0.6f;
        w[DASH] = 3.0f * m.flair + (c.rage ? 2.0f : 0.0f);
        w[JUMP] = 1.8f * m.flair + (c.below ? 2.0f : 0.0f) + (c.rage ? 1.0f : 0.0f);
        w[WALK] = (c.rage ? 0.4f : 1.2f) / m.aggro;
    }
    else
    {
        w[DASH] = 2.5f * m.flair + (c.fleeing ? 1.5f : 0.0f) + (c.rage ? 2.0f : 0.0f);
        w[WALK] = 2.5f / m.aggro;
    }
    switch (PickWeighted(w, 5))
    {
    case WEAK:  Tap(i, c.target, c.rage && c.d <= s.close ? 2 + Rand() % 2 : 1 + (c.d <= s.close && Rand() % 3 == 0), 450, now); return true;
    case HEAVY: Heavy(i, c.target, FU_NONE, now); return true;
    case DASH:  Special(i, c.target, FU_HEAVY, now); return true;
    case JUMP:  JumpAttack(i, c.target, FU_HEAVY_OR_DASH, now); return true;
    }
    return false;
}

// Bat: one swing that knocks away (taps and holds play the same swing, launching stunned or weak targets),
// jump attacks stun into a swing and reach enemies below, the spin goes into groups
static bool BatMove(int i, const MeleeCtx& c, const MeleeShape& s, DWORD now)
{
    Melee& m = g_melee[i];
    enum { SWING, JUMP, SPIN, WALK };
    float w[4] = { 0, 0, 0, 0 };
    float reach = c.below ? s.jump : s.close;
    if (c.crowd >= 2 && c.d <= s.close * 1.6f) w[SPIN] = 2.0f + 2.0f * (c.crowd - 1);
    if (c.d <= reach)
    {
        w[SWING] = 4.5f + (c.stun ? 6.0f : 0.0f) + (c.low ? 2.5f : 0.0f) + (c.atk ? 0.5f : 0.0f) + (c.air ? 1.0f : 0.0f) +
                   (c.guard ? 3.0f : 0.0f) + (c.rage ? 1.5f : 0.0f);
        w[JUMP] = c.stun ? 0.0f : 0.6f * m.flair + (c.below ? 4.0f : 0.0f) + (c.rage ? 1.0f : 0.0f);
        if (c.below && c.dy < -120.0f) w[SWING] = 0.0f;
    }
    else if (c.d <= s.jump)
    {
        w[JUMP] = 1.0f * m.flair + (c.below ? 3.0f : 0.0f) + (c.rage ? 1.5f : 0.0f);
        w[WALK] = (c.rage ? 0.6f : 2.0f) / m.aggro;
    }
    else w[WALK] = 1.0f;
    int pick = PickWeighted(w, 4);
    // Walking in holds until the bot is in swing range, so the jump is rolled about once per approach
    if (pick == WALK && c.d > reach) m.rollAt = now + 700;
    switch (pick)
    {
    case SWING: Tap(i, c.target, c.rage ? 2 : 1, 500, now); return true;
    case JUMP:  JumpAttack(i, c.target, FU_HEAVY, now); return true;
    case SPIN:
        BeginMove(i, c.target, MV_SPIN, FU_NONE, now);
        m.taps = 3 + Rand() % 3 + (c.crowd > 2);
        m.hold = 350;
        m.walk = true;
        m.end = now + m.taps * 700 + 800;
        return true;
    }
    return false;
}

// Counter sword: guards an incoming melee attack, the light combo up close or to close a gap, the
// uppercut on a target that is not swinging, the slam to approach safely or hit enemies below
static bool CounterMove(int i, const MeleeCtx& c, const MeleeShape& s, DWORD now)
{
    Melee& m = g_melee[i];
    if (c.atk && c.d <= GUARD_RANGE)
    {
        if (!m.sawAttackAt) m.sawAttackAt = now + 120 + Rand() % 160;
        if (Due(now, m.sawAttackAt) && (int)(Rand() % 100) < (int)(55.0f * m.flair * (c.guard ? 1.4f : 1.0f)))
        {
            m.sawAttackAt = 0;
            Charge(i, c.target, 550 + Rand() % 400, false, false, true, now);
            return true;
        }
        if (!Due(now, m.sawAttackAt)) return true;
    }
    else m.sawAttackAt = 0;
    if (c.stun && c.d <= s.close * 1.3f) { Heavy(i, c.target, FU_NONE, now); return true; }
    enum { COMBO, UPPER, SLAM, WALK };
    float w[4] = { 0, 0, 0, 0 };
    float reach = c.below ? 250.0f : s.close;
    if (c.d <= reach)
    {
        w[COMBO] = 3.0f + (c.fleeing ? 1.0f : 0.0f) + (c.rage ? 2.0f : 0.0f);
        w[UPPER] = 2.0f + (c.low ? 1.5f : 0.0f) - (c.atk ? 1.8f : 0.0f) + (c.guard ? 3.0f : 0.0f) + (c.rage ? 1.0f : 0.0f);
        w[SLAM] = 1.0f * m.flair + (c.below ? 4.0f : 0.0f);
    }
    else if (c.d <= s.gap)
    {
        w[COMBO] = 2.0f + (c.fleeing ? 1.0f : 0.0f) + (c.rage ? 1.5f : 0.0f);
        w[SLAM] = c.d <= s.jump ? 2.0f * m.flair + (c.below ? 3.0f : 0.0f) + (c.rage ? 1.0f : 0.0f) : 0.0f;
        w[WALK] = (c.rage ? 0.5f : 1.5f) / m.aggro;
    }
    else w[WALK] = 1.0f;
    switch (PickWeighted(w, 4))
    {
    case COMBO:
        Tap(i, c.target, c.rage ? 3 + Rand() % 2 : 2 + Rand() % 3, 520, now);
        m.then = (int)(Rand() % 100) < (c.rage ? 75 : 40) ? FU_HEAVY_MAYBE : FU_NONE;
        return true;
    case UPPER: Heavy(i, c.target, FU_NONE, now); return true;
    case SLAM:  JumpAttack(i, c.target, FU_HEAVY, now); return true;
    }
    return false;
}

// Twin blade: the two hit combo up close or on the way in, the jump attack to knock back and get away,
// the charged slam when it has the SP, carried forward with a jump when the target is further off
static bool TwinMove(int i, const MeleeCtx& c, const MeleeShape& s, DWORD now)
{
    Melee& m = g_melee[i];
    enum { COMBO, JUMP, CHARGE, WALK };
    float w[4] = { 0, 0, 0, 0 };
    bool sp = Due(now, m.spAt);
    if (c.d <= s.close)
    {
        w[COMBO] = 3.0f + (c.fleeing ? 1.5f : 0.0f) + (c.rage ? 2.0f : 0.0f);
        w[JUMP] = 1.0f + (c.air ? 2.5f : 0.0f) + (c.myLow && !c.rage ? 2.0f : 0.0f) + (c.crowd >= 2 ? 1.5f : 0.0f) +
                  (c.guard ? 2.0f : 0.0f);
        w[CHARGE] = sp ? 1.5f * m.flair + (c.stun || c.down ? 2.0f : 0.0f) + (c.crowd >= 2 ? 1.5f : 0.0f) + (c.rage ? 2.0f : 0.0f) : 0.0f;
    }
    else if (c.d <= s.gap)
    {
        w[COMBO] = (c.d <= s.close * 2.0f || c.fleeing ? 2.5f : 0.8f) + (c.rage ? 1.5f : 0.0f);
        w[JUMP] = c.air && c.d <= s.jump ? 2.0f : 0.0f;
        w[CHARGE] = sp && c.d <= 380.0f ? 1.5f * m.flair + (c.rage ? 1.5f : 0.0f) : 0.0f;
        w[WALK] = (c.rage ? 0.5f : 1.5f) / m.aggro;
    }
    else w[WALK] = 1.0f;
    switch (PickWeighted(w, 4))
    {
    case COMBO: Tap(i, c.target, 2, 300, now); return true;
    case JUMP:  JumpAttack(i, c.target, FU_NONE, now); return true;
    case CHARGE: Charge(i, c.target, 700 + Rand() % 500, true, c.d > 280.0f, false, now); return true;
    }
    return false;
}

// Vital shock: a single held attack, only on the ground. Its hits land a step ahead of the bot,
// so it starts a little way off and keeps that gap while the string goes on.
static const float VITAL_INSIDE = 100.0f;   // closer than this the hits pass by
static const float VITAL_KEEP = 170.0f;
static const float VITAL_LEAVE = 380.0f;    // the target got away, the button is let go
static const float VITAL_HEIGHT = 120.0f;
static const DWORD VITAL_HOLD_MS = 3000;

static bool VitalMove(int i, const MeleeCtx& c, const MeleeShape& s, DWORD now)
{
    if (c.d > s.close || c.d < VITAL_INSIDE || c.air || fabsf(c.dy) > VITAL_HEIGHT || Airborne(c.own)) return false;
    BeginMove(i, c.target, MV_GLUE, FU_NONE, now);
    g_melee[i].walk = true;
    g_melee[i].end = now + VITAL_HOLD_MS;
    return true;
}

// Spy dagger: slashes up close, at runners and from the air; the stab just outside slash range, at
// weak targets, or at ones walking in without swinging
static bool SpyMove(int i, const MeleeCtx& c, const MeleeShape& s, DWORD now)
{
    Melee& m = g_melee[i];
    enum { SLASH, STAB, JUMP, WALK };
    float w[4] = { 0, 0, 0, 0 };
    if (c.d <= s.close)
    {
        w[SLASH] = 3.0f + (c.fleeing ? 1.5f : 0.0f) + (c.air ? 1.0f : 0.0f) + (c.rage ? 2.0f : 0.0f);
        w[STAB] = 0.8f + (c.low ? 2.5f : 0.0f) + (c.stun ? 1.5f : 0.0f) + (c.rage ? 1.0f : 0.0f);
        w[JUMP] = c.below ? 2.0f : 0.4f * m.flair;
    }
    else if (c.d <= s.gap)
    {
        w[STAB] = 2.0f + (c.low ? 2.0f : 0.0f) + (c.closing && !c.atk ? 2.5f : 0.0f) + (c.rage ? 1.5f : 0.0f);
        w[SLASH] = c.fleeing && c.d <= s.close * 1.6f ? 2.0f : 0.0f;
        w[JUMP] = c.below && c.d <= s.jump ? 2.0f : 0.0f;
        w[WALK] = (c.rage ? 0.5f : 1.5f) / m.aggro;
    }
    else w[WALK] = 1.0f;
    switch (PickWeighted(w, 4))
    {
    case SLASH: Tap(i, c.target, c.rage ? 3 + Rand() % 2 : 2 + Rand() % 2, 330, now); return true;
    case STAB:  Special(i, c.target, FU_NONE, now); g_melee[i].end = now + 1600; return true;
    case JUMP:  JumpAttack(i, c.target, FU_NONE, now); return true;
    }
    return false;
}

// Careful bots lean on moves that knock the enemy away; bots going all in on combos and gap closers, rarely walking in
static bool PickMove(int i, int style, const MeleeCtx& c, DWORD now)
{
    const MeleeShape& s = MELEE_SHAPE[style];
    switch (style)
    {
    case MS_PLASMA:  return PlasmaMove(i, c, s, now);
    case MS_COUNTER: return CounterMove(i, c, s, now);
    case MS_BAT:     return BatMove(i, c, s, now);
    case MS_TWIN:    return TwinMove(i, c, s, now);
    case MS_VITAL:   return VitalMove(i, c, s, now);
    case MS_SPY:     return SpyMove(i, c, s, now);
    }
    return false;
}

// Weapons with no known style fight like a plasma sword, bat or counter sword, switching now and then
static int ActiveStyle(int i, int style, void* target, DWORD now)
{
    Melee& m = g_melee[i];
    if (style != MS_UNKNOWN) { m.active = style; return style; }
    if (!m.active || m.activeFor != target || Due(now, m.activeUntil))
    {
        static const int PICKS[3] = { MS_PLASMA, MS_BAT, MS_COUNTER };
        m.active = PICKS[Rand() % 3];
        m.activeFor = target;
        m.activeUntil = now + UNKNOWN_STYLE_MS + Rand() % UNKNOWN_STYLE_MS;
    }
    return m.active;
}

// Starts the follow-up of a finished move when the target is still close and can be hit
static bool FollowUp(int i, void* target, const float* bp, const float* tp, DWORD now)
{
    Melee& m = g_melee[i];
    int then = m.then;
    m.then = FU_NONE;
    if (then == FU_NONE || !target || !tp || !CanBeHit(target)) return false;
    int st = ActionId(target);
    const MeleeShape& s = MELEE_SHAPE[m.style];
    float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
    float d = sqrtf(dx * dx + dz * dz);
    bool stun = st == STATE_STUN || st == STATE_COUNTER_HIT;
    bool down = st == 14 || st == 15 || st == 20;
    bool high = fabsf(tp[1] - bp[1]) > ATTACK_HEIGHT;
    if (m.style == MS_BAT && then == FU_HEAVY)
    {
        // After a jump attack the bat walks back in and swings
        if (down || high || d > s.jump * 1.3f)
        {
            if (g_meleeNotes < 200)
            {
                g_meleeNotes++;
                BOT_LOG("bot %p drops its bat follow-up at %.0f (target state %d)", g_bots[i], d, st);
            }
            return false;
        }
        Tap(i, target, 1 + (Rand() % 3 == 0), 500, now);
        m.walk = true;
        m.end += 700;
        if (g_meleeNotes < 200)
        {
            g_meleeNotes++;
            BOT_LOG("bot %p follows up with a bat swing at %.0f (target state %d)", g_bots[i], d, st);
        }
        return true;
    }
    if (down || high) return false;
    if (then == FU_HEAVY_OR_DASH)
    {
        if (stun || d <= s.close) Heavy(i, target, FU_NONE, now);
        else if (d <= s.gap) Special(i, target, FU_HEAVY, now);
        else return false;
    }
    else if (then == FU_HEAVY_MAYBE)
    {
        if (d > s.close * 1.4f || Rand() % 100 >= 55) return false;
        Heavy(i, target, FU_NONE, now);
    }
    else
    {
        if (d > s.close * 1.4f) return false;
        Heavy(i, target, FU_NONE, now);
    }
    if (g_meleeNotes < 200)
    {
        g_meleeNotes++;
        BOT_LOG("bot %p follows up with %s at %.0f", g_bots[i], MOVE_NAME[m.move], d);
    }
    return true;
}

static void EndMove(int i, void* bot, DWORD now, bool hit)
{
    Melee& m = g_melee[i];
    float zero[3] = { 0, 0, 0 };
    if (m.held1) SendInput(bot, INPUT_ATTACK1_END, zero);
    if (m.held2) SendInput(bot, INPUT_ATTACK2_END, zero);
    m.held1 = m.held2 = false;
    m.move = MV_NONE;
    if (hit) m.then = FU_NONE;
    // Going all in it strings moves together with barely a pause
    m.cool = now + (DWORD)((150 + Rand() % 250) / m.aggro * (g_move[i].plan == PLAN_RUSH ? 0.4f : 1.0f));
}

// One tick of the bot's melee move. tp is null when the target is gone.
// Returns false once the move and its follow-up are done.
static bool StepMelee(int i, void* bot, const float* bp, void* target, const float* tp, bool& walking, DWORD now, bool& ok)
{
    Melee& m = g_melee[i];
    DWORD t = now - m.start;
    int own = ActionId(bot);
    float d[3] = { 0, 0, 0 };
    if (tp) MeleeDir(bp, tp, d);
    bool face = d[0] != 0.0f || d[2] != 0.0f;

    if (Hit(own) && m.step > 0)
    {
        EndMove(i, bot, now, true);
        return false;
    }
    if (Attacking(own) || Airborne(own) || own == STATE_COUNTERATTACK) m.seen = true;
    else if (!m.seen && m.step > 0 && t >= 400 && m.move != MV_JUMP && !m.startState)
    {
        m.startState = own ? own : -1;
        if (g_meleeNotes < 200)
        {
            g_meleeNotes++;
            BOT_LOG("bot %p %s %s never started (state %d)", bot, STYLE_NAME[m.style], MOVE_NAME[m.move], own);
        }
        // A charge that never starts is out of SP
        if (m.move == MV_RHOLD && !m.guard) m.spAt = now + TWIN_SP_RETRY_MS;
    }
    bool settled = m.step > 0 && t >= 300 && !Attacking(own) && !Airborne(own) && own != STATE_COUNTERATTACK;

    switch (m.move)
    {
    case MV_MASH:
        if (m.done == 0 && m.walk && tp && face && t < 700)
        {
            float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
            if (dx * dx + dz * dz > 130.0f * 130.0f)
            {
                ok = SendInput(bot, INPUT_MOVE, d);
                walking = true;
                return true;
            }
        }
        if (m.done < m.taps && Due(now, m.at) && (m.done == 0 || !settled))
        {
            if (face) FaceDir(bot, d);
            ok = SendInput(bot, INPUT_MELEE_WEAK, d);
            m.done++;
            m.step = 1;
            m.at = now + m.hold;
            return true;
        }
        if (!settled && !Due(now, m.end)) return true;
        break;

    case MV_HEAVY:
        if (m.step == 0)
        {
            if (face) FaceDir(bot, d);
            ok = SendInput(bot, INPUT_ATTACK1_DOWN, d);
            m.held1 = true;
            m.step = 1;
            return true;
        }
        if (m.held1)
        {
            if (t < 550)
            {
                if (m.step == 1 && t >= 250) { ok = SendInput(bot, INPUT_ATTACK1_LONG, d); m.step = 2; }
                else ok = SendInput(bot, INPUT_ATTACK1_HOLD, d);
                return true;
            }
            ok = SendInput(bot, INPUT_ATTACK1_END, d);
            m.held1 = false;
            return true;
        }
        if (!settled && !Due(now, m.end)) return true;
        break;

    case MV_RTAP:
        if (m.step == 0)
        {
            if (face) FaceDir(bot, d);
            ok = SendInput(bot, INPUT_ATTACK2_DOWN, d);
            m.held2 = true;
            m.step = 1;
            return true;
        }
        if (m.held2)
        {
            if (t < 100) { ok = SendInput(bot, INPUT_ATTACK2_HOLD, d); return true; }
            ok = SendInput(bot, INPUT_ATTACK2_TAP, d);
            if (ok) ok = SendInput(bot, INPUT_ATTACK2_END, d);
            m.held2 = false;
            return true;
        }
        if (!settled && !Due(now, m.end)) return true;
        break;

    case MV_RHOLD:
        if (m.step == 0)
        {
            if (face) FaceDir(bot, d);
            ok = SendInput(bot, INPUT_ATTACK2_DOWN, d);
            m.held2 = true;
            m.step = 1;
            return true;
        }
        if (m.held2)
        {
            bool release = t >= m.hold;
            if (m.guard)
            {
                // A parried attack stuns the attacker: drop the guard and uppercut
                int tst = target ? ActionId(target) : 0;
                if (own == STATE_COUNTERATTACK || tst == STATE_STUN || tst == STATE_COUNTER_HIT)
                {
                    release = true;
                    m.then = FU_HEAVY;
                }
                else if (t >= 300 && target && !Attacking(tst)) release = true;
            }
            else if (m.startState) release = true;
            if (!release)
            {
                ok = SendInput(bot, INPUT_ATTACK2_HOLD, d);
                if (ok && m.walk && tp && face)
                {
                    float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
                    if (dx * dx + dz * dz > 120.0f * 120.0f) { ok = SendInput(bot, INPUT_MOVE, d); walking = true; }
                    else FaceDir(bot, d);
                }
                return true;
            }
            if (m.jumpRelease && !m.guard && tp)
            {
                ok = SendInput(bot, INPUT_MOVE, d);
                if (ok) ok = SendInput(bot, INPUT_JUMP, d);
                walking = true;
            }
            else if (face) FaceDir(bot, d);
            if (ok) ok = SendInput(bot, INPUT_ATTACK2_END, d);
            m.held2 = false;
            if (!m.guard && !m.startState) m.spAt = now + TWIN_SP_REFILL_MS;
            m.step = 2;
            m.at = now;
            return true;
        }
        if (now - m.at < 250 || (!settled && !Due(now, m.end))) return true;
        break;

    case MV_SPIN:
        if (m.done < m.taps && Due(now, m.at))
        {
            ok = SendInput(bot, INPUT_ATTACK2_DOWN, d);
            if (ok) ok = SendInput(bot, INPUT_ATTACK2_TAP, d);
            if (ok) ok = SendInput(bot, INPUT_ATTACK2_END, d);
            m.done++;
            m.step = 1;
            m.at = now + m.hold;
        }
        if (m.walk && tp && face)
        {
            float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
            if (dx * dx + dz * dz > 80.0f * 80.0f) { ok = ok && SendInput(bot, INPUT_MOVE, d); walking = true; }
        }
        if (m.done < m.taps || (!settled && !Due(now, m.end))) return true;
        break;

    case MV_JUMP:
        if (m.step == 0)
        {
            if (face) FaceDir(bot, d);
            ok = SendInput(bot, INPUT_MOVE, d);
            if (ok) ok = SendInput(bot, INPUT_JUMP, d);
            walking = true;
            m.step = 1;
            return true;
        }
        if (m.step == 1)
        {
            if ((Airborne(own) && t >= 120) || t >= 300)
            {
                if (face) FaceDir(bot, d);
                ok = SendInput(bot, INPUT_MELEE_WEAK, d);
                m.step = 2;
                m.at = now;
                if (!Airborne(own) && g_meleeNotes < 200)
                {
                    g_meleeNotes++;
                    BOT_LOG("bot %p jump never left the ground (state %d)", bot, own);
                }
            }
            else
            {
                ok = SendInput(bot, INPUT_MOVE, d);
                walking = true;
            }
            return true;
        }
        if (now - m.at < 300 || ((Attacking(own) || Airborne(own)) && !Due(now, m.end))) return true;
        break;

    case MV_GLUE:
    {
        float gap = 0.0f;
        if (tp)
        {
            float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
            gap = sqrtf(dx * dx + dz * dz);
        }
        if (m.step == 0)
        {
            // A run or a jump ends first, the attack only starts standing on the ground
            if (own == STATE_FASTRUN) { ok = SendInput(bot, INPUT_FASTRUN_END, d); if (ok) ok = SendInput(bot, INPUT_STOP, d); return true; }
            if (Airborne(own))
            {
                if (!Due(now, m.end) && tp) return true;
                break;
            }
            if (walking) { ok = SendInput(bot, INPUT_STOP, d); walking = false; }
            if (face) FaceDir(bot, d);
            if (ok) ok = SendInput(bot, INPUT_ATTACK1_DOWN, d);
            m.held1 = true;
            m.step = 1;
            m.start = now;
            return true;
        }
        if (m.held1)
        {
            // The button stays down for the whole string, let go once it ends or the target is gone
            bool over = !tp || !CanBeHit(target) || (m.seen && t >= 300 && !Attacking(own)) || (!m.seen && t >= 900) ||
                        (t >= 600 && gap > VITAL_LEAVE) || Due(now, m.end);
            if (!over)
            {
                if (m.step == 1 && t >= 250) { ok = SendInput(bot, INPUT_ATTACK1_LONG, d); m.step = 2; }
                else ok = SendInput(bot, INPUT_ATTACK1_HOLD, d);
                if (ok && face)
                {
                    float back[3] = { -d[0], 0.0f, -d[2] };
                    if (gap > VITAL_KEEP + 30.0f) { ok = SendInput(bot, INPUT_MOVE, d); walking = true; }
                    else if (gap < VITAL_INSIDE) { ok = SendInput(bot, INPUT_MOVE, back); walking = true; }
                    else if (walking) { ok = SendInput(bot, INPUT_STOP, d); walking = false; }
                    if (ok) FaceDir(bot, d);
                }
                return true;
            }
            ok = SendInput(bot, INPUT_ATTACK1_END, d);
            m.held1 = false;
            if (walking && ok) { ok = SendInput(bot, INPUT_STOP, d); walking = false; }
            return true;
        }
        if (!settled && !Due(now, m.end)) return true;
        break;
    }
    }

    EndMove(i, bot, now, false);
    if (ok && FollowUp(i, target, bp, tp, now)) return true;
    return false;
}

// The target's state as seen from the bot, for picking a move
static void ReadMelee(int i, void* bot, const Fighter* f, int n, int t, bool ffa, const float* bp, MeleeCtx& c, DWORD now)
{
    Melee& m = g_melee[i];
    const float* tp = f[t].pos;
    float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
    c.target = f[t].actor;
    c.d = sqrtf(dx * dx + dz * dz);
    c.dy = tp[1] - bp[1];
    c.st = ActionId(f[t].actor);
    c.own = ActionId(bot);
    c.below = c.dy < -70.0f;
    c.air = Airborne(c.st);
    c.atk = AttackKind(f[t].actor, c.st) == 1;
    c.stun = c.st == STATE_STUN || c.st == STATE_COUNTER_HIT;
    c.down = c.st == 14 || c.st == 15 || c.st == 20;
    c.hurt = c.st >= 16 && c.st <= 18;
    c.low = ActorHp(f[t].actor) < LOW_HP;
    c.myLow = ActorHp(bot) < LOW_HP;
    c.rage = g_move[i].plan == PLAN_RUSH;
    c.guard = !c.rage && HpFrac(bot) <= GUARD_HP_SHARE;
    c.crowd = 0;
    for (int j = 0; j < n; j++)
    {
        if (!f[j].up || !IsEnemy(f, i, j, ffa)) continue;
        float ex = f[j].pos[0] - bp[0], ez = f[j].pos[2] - bp[2];
        if (ex * ex + ez * ez < CROWD_RANGE * CROWD_RANGE && fabsf(f[j].pos[1] - bp[1]) < ATTACK_HEIGHT) c.crowd++;
    }
    // How fast the target closes in, smoothed over a few ticks
    if (m.target == f[t].actor && m.distAt && now - m.distAt < 500)
    {
        float dt = (now - m.distAt) / 1000.0f;
        if (dt > 0.01f) m.closing = m.closing * 0.6f + (m.lastDist - c.d) / dt * 0.4f;
    }
    else m.closing = 0.0f;
    m.target = f[t].actor;
    m.lastDist = c.d;
    m.distAt = now;
    c.closing = m.closing > 150.0f;
    c.fleeing = m.closing < -150.0f;
}

// Melee against target t with the held weapon. Returns false when the bot should walk to the target instead.
static bool MeleeFight(int i, void* bot, const Fighter* f, int n, int t, bool ffa, int held, bool& walking, DWORD now, bool& ok)
{
    Melee& m = g_melee[i];
    const float* bp = f[i].pos;
    const float* tp = f[t].pos;
    MeleeCtx c;
    ReadMelee(i, bot, f, n, t, ffa, bp, c, now);
    int style = ActiveStyle(i, held >= 0 ? g_kit[i].style[held] : MS_UNKNOWN, c.target, now);
    m.style = style;
    const MeleeShape& s = MELEE_SHAPE[style];
    float reach = s.close;
    if (s.gap > reach) reach = s.gap;
    if (s.jump > reach) reach = s.jump;
    bool lowReach = (style == MS_BAT || style == MS_COUNTER || style == MS_SPY) && c.below && c.d <= s.jump;
    if (c.d > reach || (c.dy > ATTACK_HEIGHT || (c.dy < -ATTACK_HEIGHT && !(lowReach && c.dy > -400.0f)))) return false;
    if (!InSight(i, bp, tp, c.target, now) || !InOpen(i, c.target)) return false;
    // Back on its feet after dodging an attack: strikes back right away
    Move& mv = g_move[i];
    bool counter = mv.counterUntil && Due(now, mv.counterAt) && !Due(now, mv.counterUntil) &&
                   (c.own == STATE_NORMAL || c.own == STATE_MOVING || c.own == STATE_FASTRUN);
    if (counter) m.cool = m.rollAt = now;
    // Knocked down targets get up before the next move
    if (c.down || !CanBeHit(c.target) || !Due(now, m.cool) || Attacking(c.own))
    {
        if (c.d > s.close * 0.9f) return false;
        float d[3];
        MeleeDir(bp, tp, d);
        if (walking) { ok = SendInput(bot, INPUT_STOP, d); walking = false; }
        if (ok) FaceDir(bot, d);
        return true;
    }
    bool picked = false;
    for (int k = 0; k < (counter ? 3 : 1) && !picked; k++)
        picked = Due(now, m.rollAt) && PickMove(i, style, c, now) && m.move != MV_NONE;
    if (counter && picked)
    {
        mv.counterUntil = 0;
        if (g_meleeNotes < 200) { g_meleeNotes++; BOT_LOG("bot %p strikes back after a dodge", bot); }
    }
    if (!picked)
    {
        // A walk-in pick holds for a moment so the bot does not re-roll every tick
        if (Due(now, m.rollAt)) m.rollAt = now + 120 + Rand() % 130;
        if (c.d > s.close * 0.9f) return false;
        float d[3];
        MeleeDir(bp, tp, d);
        // Too close for the vital shock's hits: steps back out to its range
        if (style == MS_VITAL && c.d < VITAL_INSIDE && !Airborne(c.own))
        {
            float back[3] = { -d[0], 0.0f, -d[2] };
            ok = SendInput(bot, INPUT_MOVE, back);
            walking = true;
            if (ok) FaceDir(bot, d);
            return true;
        }
        if (walking) { ok = SendInput(bot, INPUT_STOP, d); walking = false; }
        if (ok) FaceDir(bot, d);
        return true;
    }
    m.style = style;
    NoteMove(i, c);
    if (m.move != MV_JUMP && m.move != MV_SPIN && m.move != MV_GLUE && !(m.move == MV_RHOLD && m.walk) && walking)
    {
        float zero[3] = { 0, 0, 0 };
        ok = SendInput(bot, INPUT_STOP, zero);
        walking = false;
    }
    if (ok) StepMelee(i, bot, bp, c.target, tp, walking, now, ok);
    return true;
}

// Well above the floor under it
static bool AboveFloor(const float* p)
{
    const NavMesh* mesh = MapNavGet();
    int node = mesh ? mesh->Nearest({ p[0], p[1], p[2] }) : -1;
    if (node < 0) return false;
    const Vec3& v = mesh->Node(node);
    float dx = v.x - p[0], dz = v.z - p[2];
    return p[1] - v.y > AIR_HEIGHT && dx * dx + dz * dz < 80.0f * 80.0f;
}

// Shifts the bot a little sideways and starts its fall over so it drops to the floor
static void DropDead(int i, void* bot, const float* p)
{
    float a = (Rand() % 6283) / 1000.0f, r = 30.0f + (float)(Rand() % 31);
    float q[3] = { p[0] + cosf(a) * r, p[1], p[2] + sinf(a) * r };
    BOT_LOG("bot %p out of HP in the air (action %d), dropped at %.1f %.1f %.1f", bot, ActionId(bot), q[0], q[1], q[2]);
    StandStill(bot);
    MoveActor(bot, q);
    EnterState(bot, STATE_NORMAL);
    EnterState(bot, STATE_AIRBORNE);
    g_botNav[i] = BotNavState();
    g_unstick[i].deadSince = 0;
}

// The fighter this bot stands on top of or inside, -1 when clear. The upper one gets off, at the same height the later bot does.
static int StackedOn(int i, const Fighter* f, int n)
{
    const float* p = f[i].pos;
    int other = -1;
    for (int j = 0; j < n; j++)
    {
        if (j == i || !f[j].actor || !f[j].up) continue;
        float dx = f[j].pos[0] - p[0], dz = f[j].pos[2] - p[2], dy = p[1] - f[j].pos[1];
        if (dx * dx + dz * dz > 50.0f * 50.0f || fabsf(dy) > 260.0f) continue;
        if (dy > 30.0f || (dy >= -30.0f && (j < i || j >= MAX_BOTS))) other = j;
    }
    return other;
}

// Walks off whoever it stands on, away from their middle, turning further round on each new try
static void StartStepOff(int i, void* bot, const Fighter* f, int other, DWORD now)
{
    Unstick& u = g_unstick[i];
    float dx = f[i].pos[0] - f[other].pos[0], dz = f[i].pos[2] - f[other].pos[2];
    float a = sqrtf(dx * dx + dz * dz) < 5.0f ? (Rand() % 6283) / 1000.0f : atan2f(dz, dx);
    a += u.offTries * 1.9f;
    u.offDir[0] = cosf(a); u.offDir[1] = 0.0f; u.offDir[2] = sinf(a);
    u.offUntil = now + 900 + Rand() % 400;
    u.jumpAt = now;
    u.offTries++;
    g_botNav[i] = BotNavState();
    g_aim[i].at = 0;
    BOT_LOG("bot %p stands on %p (%.0f above), stepping off (try %d)", bot, f[other].actor, f[i].pos[1] - f[other].pos[1], u.offTries);
}

// Keeps walking the step-off way, jumping while it's still on top of someone
static void StepOff(int i, void* bot, const Fighter* f, int n, DWORD now)
{
    Unstick& u = g_unstick[i];
    int st = ActionId(bot);
    bool ok = true;
    if (Due(now, u.jumpAt) && (st == STATE_NORMAL || st == STATE_MOVING) && StackedOn(i, f, n) >= 0)
    {
        ok = SendInput(bot, INPUT_JUMP, u.offDir);
        u.jumpAt = now + 700;
    }
    if (ok) ok = SendInput(bot, INPUT_MOVE, u.offDir);
    g_botNav[i].walking = true;
    if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
}

// Failsafes for bots out of HP but frozen in the air, or standing on top of / inside someone
static bool UnstickBot(int i, const Fighter* f, int n, DWORD now)
{
    Unstick& u = g_unstick[i];
    void* bot = f[i].actor;
    if (!bot || g_life[i].step != LIFE_ALIVE) return false;
    if (u.offUntil && (!f[i].up || Due(now, u.offUntil))) u.offUntil = 0;
    if (u.offUntil) { StepOff(i, bot, f, n, now); return true; }
    if (!Due(now, u.checkAt)) return false;
    u.checkAt = now + 100;
    const float* p = f[i].pos;
    int act = ActionId(bot);
    float dy = p[1] - u.lastY;
    u.lastY = p[1];

    // Out of HP but frozen in the air in a hit or death pose
    bool dead = ActorHp(bot) <= 0.0f;
    if (!dead) u.deadAt = 0;
    else if (!u.deadAt) u.deadAt = now;
    if (!dead || fabsf(dy) > 1.0f || !(act == STATE_AIRBORNE || AboveFloor(p))) u.deadSince = 0;
    else if (!u.deadSince) u.deadSince = now;
    else if (now - u.deadSince > DEAD_STALL_MS) { DropDead(i, bot, p); return true; }
    // Still not dying well after the fall, finish it so it respawns
    if (dead && u.deadAt && now - u.deadAt > 3000 && act != STATE_DEATH)
    {
        BOT_LOG("bot %p out of HP for 3 s (action %d), forced into death", bot, act);
        EnterState(bot, STATE_DEATH);
        u.deadAt = 0;
        return true;
    }

    if (!f[i].up) { u.stackSince = 0; u.offTries = 0; return false; }
    int other = StackedOn(i, f, n);
    if (other < 0) { u.stackSince = 0; u.offTries = 0; }
    else if (!u.stackSince) u.stackSince = now;
    else if (now - u.stackSince > STEP_OFF_MS && now - u.stackSince <= STACK_MS)
    {
        StartStepOff(i, bot, f, other, now);
        StepOff(i, bot, f, n, now);
        return true;
    }
    else if (now - u.stackSince > STACK_MS)
    {
        float base[3] = { p[0], p[1] < f[other].pos[1] ? p[1] : f[other].pos[1], p[2] }, q[3];
        u.stackSince = 0;
        if (!FreeSpotNear(base, bot, q)) return false;
        BOT_LOG("bot %p stacked on %p, moved to %.1f %.1f %.1f", bot, f[other].actor, q[0], q[1], q[2]);
        MoveActor(bot, q);
        StandStill(bot);
        g_botNav[i] = BotNavState();
        return true;
    }
    return false;
}

// Spawn areas of the map for where bots go, gathered once its navmesh is there. Maps without
// spawn points the bots can find get roaming only.
static int g_brainTries;
static DWORD g_brainAt;
static void SetupBrainMap(const NavMesh* mesh, DWORD now)
{
    if (!mesh || BrainHasMap(mesh) || !Due(now, g_brainAt)) return;
    g_brainAt = now + 2000;
    g_brainTries++;
    bool rounds = false;
    __try { rounds = ((uint8_t (__fastcall*)(void*))0x45A860)(0) != 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    Vec3 spawns[4 * MAX_POINTS];
    uint8_t keys[4 * MAX_POINTS];
    int count = 0;
    for (uint32_t key = 0; key < 4; key++)
    {
        Point3 pts[MAX_POINTS], rots[MAX_POINTS];
        int k = AreaPoints(rounds ? ADDR_ROUND_POS : ADDR_SPAWN_POS, key, pts, rots);
        for (int j = 0; j < k; j++)
        {
            keys[count] = (uint8_t)key;
            spawns[count++] = { pts[j][0], pts[j][1], pts[j][2] };
        }
    }
    if (!count && g_brainTries < 5) return;
    int open = 0;
    int areas = BrainSetMap(mesh, spawns, keys, count, &open);
    BOT_LOG("bots roam the map: %d spawn points in %d areas, %d of them can be walked to, %d only near them",
            count, areas, open, BrainNearbyAreas());
}

// Running, cover, dodging and repositioning
static const float SP_TOP = 110.0f;
static const float RUN_START_SP = 1.0f;       // the game lets a run start with this much
static const float RUN_WANT_SP = 26.0f;       // bots only start a run they can keep going a while
static const float CHASE_RUN_SP = 15.0f;      // closing in on someone to hit a short run is worth it
static const float CHASE_RUN_ROOM = 300.0f;
static const float RUN_DRAIN_SP = 10.0f;      // per second of fast running
static const float DODGE_SP = 20.0f;
static const float WALL_JUMP_SP = 20.0f;
static const float STUN_BREAK_SP = 90.0f;
static const float RUN_ROOM = 350.0f;         // straight clear way ahead a fast run needs to start
static const float RUN_ROOM_KEEP = 180.0f;    // a run ends when less is left, before the bend
static const DWORD RUN_DIP_MS = 150;          // a run carries on through a dip in the way ahead this short
static const DWORD RUN_RETRY_MS = 600;        // a run cut short by the way ahead waits this long to start again
static const float JUMP_RUN_ROOM = 520.0f;
static const float DODGE_RANGE = 260.0f;
static const float COVER_RANGE = 900.0f;
static const float BERSERK_RANGE = 900.0f;    // going all in only starts with the enemy this close
static const float SHORT_GUN_RANGE = 1700.0f;  // guns up to this range are fought with when going all in
static const float REGROUP_RANGE = 3500.0f;
static const char* const PLAN_NAME[] = { "none", "flee", "go all in", "retreat", "run aside", "get clear of a bomb", "regroup",
                                         "get to cover" };
static int g_moveNotes;
static int g_runNotes;
static int g_shortRunNotes;

static float ActorFloat(void* actor, int off, float fail)
{
    __try { return (*(float (__fastcall***)(void*, void*))actor)[off / 4](actor, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return fail; }
}

// SP and its most are kept by key in the actor's stat map; false when the key is not there
static bool MapSp(void* actor, int key, float& out)
{
    typedef char (__fastcall* MapGet)(void* map, void* edx, int key, float* out);
    out = 0.0f;
    __try
    {
        char found = ((MapGet)0x45B980)((char*)actor + 0x1F8, 0, key, &out);
        return found != 0 && _finite(out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool EngineSp(void* actor, float& sp, float& top)
{
    if (!MapSp(actor, 1, sp) || !MapSp(actor, 2, top)) return false;
    return top > 0.0f && top <= 1000.0f && sp >= -1.0f && sp <= top + 1.0f;
}

// SP refills at the rate seen on the local player once it has been measured
static float g_spRegen = 20.0f;
static DWORD g_spRegenDelay = 500;
static int g_spRegenNotes;
struct SpWatch { float sp; DWORD at, dropAt; bool running, valid, waiting; };
static SpWatch g_spWatch;

static void WatchLocalSp(void* local, DWORD now)
{
    SpWatch& w = g_spWatch;
    if (!local) { w.valid = false; return; }
    if (w.valid && now - w.at < 200) return;
    float sp, top;
    bool running = ActionId(local) == STATE_FASTRUN;
    if (!EngineSp(local, sp, top)) { w.valid = false; return; }
    if (w.valid && now - w.at <= 500)
    {
        if (sp < w.sp - 0.5f || running) { w.dropAt = now; w.waiting = true; }
        else if (sp > w.sp + 0.1f && !running && !w.running && sp < top - 0.5f)
        {
            float rate = (sp - w.sp) * 1000.0f / (float)(now - w.at);
            if (rate > 1.0f && rate < 300.0f)
            {
                g_spRegen = g_spRegenNotes ? g_spRegen * 0.8f + rate * 0.2f : rate;
                if (w.waiting && w.dropAt)
                {
                    DWORD delay = now - w.dropAt;
                    if (delay < 5000) g_spRegenDelay = g_spRegenNotes ? (g_spRegenDelay * 4 + delay) / 5 : delay;
                }
                if (g_spRegenNotes < 10)
                {
                    g_spRegenNotes++;
                    BOT_LOG("local SP refills %.1f/s (now %.1f/s, starts %lu ms after use), SP %.1f of %.1f",
                            rate, g_spRegen, g_spRegenDelay, sp, top);
                }
            }
            w.waiting = false;
        }
    }
    w.sp = sp;
    w.at = now;
    w.running = running;
    w.valid = true;
}

// A bot's SP: the game's own when its actor keeps one, otherwise a pool kept here with the
// same costs, draining while fast running and refilling after a short wait otherwise
static float BotSp(int i, void* bot, DWORD now)
{
    Move& mv = g_move[i];
    float sp, top;
    int mode = EngineSp(bot, sp, top) ? 1 : 2;
    if (mode != mv.spMode)
    {
        if (g_moveNotes < 200)
        {
            g_moveNotes++;
            if (mode == 1) BOT_LOG("bot %p uses the game's SP: %.1f of %.1f", bot, sp, top);
            else BOT_LOG("bot %p has no SP of its own, keeping one for it", bot);
        }
        mv.spMode = mode;
        mv.spAt = now;
    }
    if (mode == 1) return sp;
    float dt = (float)(now - mv.spAt) * 0.001f;
    mv.spAt = now;
    if (dt > 0.0f)
    {
        if (ActionId(bot) == STATE_FASTRUN)
        {
            mv.spGone += RUN_DRAIN_SP * dt;
            mv.spUsedAt = now;
            g_usage[i].spUsed += RUN_DRAIN_SP * dt;
        }
        else if (now - mv.spUsedAt >= g_spRegenDelay) mv.spGone -= g_spRegen * dt;
    }
    if (mv.spGone < 0.0f) mv.spGone = 0.0f;
    if (mv.spGone > SP_TOP) mv.spGone = SP_TOP;
    return SP_TOP - mv.spGone;
}

// Reports what each bot used every half minute
static void ReportUsage(int i, void* bot, DWORD now)
{
    Usage& u = g_usage[i];
    float sp = BotSp(i, bot, now);
    if (!u.at) { u = Usage(); u.at = now; u.spLow = sp; return; }
    if (sp < u.spLow) u.spLow = sp;
    if (now - u.at < 30000) return;
    if (g_usageNotes < 400)
    {
        g_usageNotes++;
        BOT_LOG("bot %p last %lus: SP now %.0f lowest %.0f, used %.0f, %d moves held back for SP, %d reloads, %d weapons ran dry",
                bot, (now - u.at) / 1000, sp, u.spLow, u.spUsed, u.spShort, u.reloads, u.dryOut);
    }
    u = Usage();
    u.at = now;
    u.spLow = sp;
}

// Whether the bot has the SP for a move, counting the times it does not
static bool EnoughSp(int i, void* bot, float need, DWORD now)
{
    if (BotSp(i, bot, now) >= need) return true;
    g_usage[i].spShort++;
    return false;
}

// Takes SP for a move from the bot's own pool; the game takes it itself from actors that keep one
static void SpendSp(int i, void* bot, float cost, DWORD now)
{
    Move& mv = g_move[i];
    BotSp(i, bot, now);
    g_usage[i].spUsed += cost;
    if (mv.spMode == 1) return;
    mv.spGone += cost;
    if (mv.spGone > SP_TOP) mv.spGone = SP_TOP;
    mv.spUsedAt = now;
}

// HP as a share of the actor's most
static float HpFrac(void* actor)
{
    float hp = ActorHp(actor), most = ActorFloat(actor, 0x9C, 100.0f);
    if (!_finite(most) || most <= 0.0f) most = 100.0f;
    float k = hp / most;
    return !_finite(k) ? 1.0f : k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k;
}


static bool HoldsMelee(void* actor)
{
    uint32_t item = HeldItem(actor);
    return item && item / 10000 % 100 == 0;
}

// Long range guns a bot keeps its distance with
static bool Sniping(const WeaponInfo& w)
{
    return w.cls == WC_CHARGE || w.snipe || w.flex;
}

// The weapon a bot going all in fights with: melee up close, a short range gun further off or with no
// melee weapon; -1 with neither or the enemy out of reach
static int RageSlot(int i, float dist, int held)
{
    if (dist > BERSERK_RANGE * 1.6f) return -1;
    const Kit& k = g_kit[i];
    uint8_t dry = g_gun[i].dry;
    int melee = -1, gun = -1;
    if (held == g_gg[i].vital) held = -1;
    for (int s = 0; s < 3; s++)
    {
        const WeaponInfo& w = k.w[s];
        if (s == g_gg[i].vital) continue;
        if (w.cls == WC_MELEE) { if (melee < 0) melee = s; continue; }
        if (!IsGun(w) || (dry & (1 << s)) || Sniping(w) || w.bomb || w.range > SHORT_GUN_RANGE) continue;
        if (gun < 0 || w.range < k.w[gun].range) gun = s;
    }
    if (melee < 0) return gun;
    if (gun < 0) return melee;
    bool holdsMelee = held >= 0 && k.w[held].cls == WC_MELEE;
    return dist <= (holdsMelee ? 650.0f : 500.0f) ? melee : gun;
}

// Logs how a move turned out a moment after it was input
static void NoteMove(int i, void* bot, const char* what, DWORD now)
{
    Move& mv = g_move[i];
    if (g_moveNotes >= 200) return;
    mv.note = what;
    mv.noteAt = now + 350;
    mv.noteState = ActionId(bot);
    mv.noteSp = BotSp(i, bot, now);
}

static void CheckNote(int i, void* bot, DWORD now)
{
    Move& mv = g_move[i];
    if (!mv.note || !Due(now, mv.noteAt)) return;
    if (g_moveNotes < 200)
    {
        g_moveNotes++;
        BOT_LOG("bot %p %s: state %d -> %d, SP %.0f -> %.0f", bot, mv.note, mv.noteState, ActionId(bot), mv.noteSp, BotSp(i, bot, now));
    }
    mv.note = 0;
}

static int NearestEnemy(int i, const Fighter* f, int n, bool ffa, float range)
{
    const float* bp = f[i].pos;
    int best = -1;
    float bd = range * range;
    for (int j = 0; j < n; j++)
    {
        if (!f[j].up || !IsEnemy(f, i, j, ffa) || fabsf(f[j].pos[1] - bp[1]) > ATTACK_HEIGHT) continue;
        float dx = f[j].pos[0] - bp[0], dz = f[j].pos[2] - bp[2];
        float d = dx * dx + dz * dz;
        if (d < bd) { bd = d; best = j; }
    }
    return best;
}

// How fast the watched target moves away from the bot; negative when it comes closer
static float TargetAway(int i, const float* bp, const float* tp)
{
    const Sense& s = g_sense[i];
    float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
    float len = sqrtf(dx * dx + dz * dz);
    if (len < 1.0f) return 0.0f;
    float v = (s.vel[0] * dx + s.vel[1] * dz) / len;
    return _finite(v) ? v : 0.0f;
}

// A wall within reach the way (dx, dz) goes, tall enough to kick off from
static bool WallAt(const float* bp, float dx, float dz, float reach)
{
    const Sight* s = MapSightGet();
    if (!s) return false;
    static const float H[] = { 60.0f, 160.0f, 260.0f };
    for (int k = 0; k < 3; k++)
    {
        Vec3 a = { bp[0], bp[1] + H[k], bp[2] }, b = { bp[0] + dx * reach, bp[1] + H[k], bp[2] + dz * reach };
        if (!s->Blocked(a, b)) return false;
    }
    return true;
}

// No floor a short way under the spots halfway and reach along (dx, dz): moving there goes off a ledge
static bool DropAt(const float* bp, float dx, float dz, float reach)
{
    const Sight* s = MapSightGet();
    if (!s) return false;
    for (int k = 1; k <= 2; k++)
    {
        float r = reach * 0.5f * k;
        Vec3 a = { bp[0] + dx * r, bp[1] + 60.0f, bp[2] + dz * r }, b = { a.x, bp[1] - 600.0f, a.z };
        if (!s->Blocked(a, b)) return true;
    }
    return false;
}

// A dodge to a side of face that keeps the bot on the floor, 0 when both sides go off a ledge
static const float DODGE_REACH = 450.0f;
static int DodgeSide(void* bot, const float* face)
{
    float bp[3];
    int first = Rand() % 2 ? INPUT_DODGE_LEFT : INPUT_DODGE_RIGHT;
    if (!GetPos(bot, bp)) return first;
    // A left dodge moves to the left of where the actor faces
    float lx = -face[2], lz = face[0];
    bool leftOk = !DropAt(bp, lx, lz, DODGE_REACH), rightOk = !DropAt(bp, -lx, -lz, DODGE_REACH);
    if (first == INPUT_DODGE_LEFT ? leftOk : rightOk) return first;
    if (first == INPUT_DODGE_LEFT ? rightOk : leftOk) return first == INPUT_DODGE_LEFT ? INPUT_DODGE_RIGHT : INPUT_DODGE_LEFT;
    return 0;
}

// Crouched, the bot is out of sight from where it was shot from
static bool CoverFrom(const float* from, const float* bp)
{
    const Sight* s = MapSightGet();
    if (!s) return false;
    Vec3 a = { from[0], from[1] + EYE_HEIGHT, from[2] }, b = { bp[0], bp[1] + 50.0f, bp[2] };
    float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    float len = sqrtf(dx * dx + dy * dy + dz * dz);
    if (len < 100.0f) return false;
    float k = 30.0f / len;
    a.x += dx * k; a.y += dy * k; a.z += dz * k;
    return s->Blocked(a, b);
}

// Cover only holds with no enemy close by, few around, and none in range seeing the crouched bot at bp
static const float COVER_CLEAR_RANGE = 1000.0f;
static const float COVER_CROWD_RANGE = 2000.0f;
static const int COVER_CROWD = 3;
static const float COVER_SIGHT_RANGE = 4000.0f;

static bool CoverSafe(int i, const Fighter* f, int n, bool ffa, const float* bp)
{
    int crowd = 0;
    for (int j = 0; j < n; j++)
    {
        if (j == i || !f[j].up || !IsEnemy(f, i, j, ffa)) continue;
        float dx = f[j].pos[0] - bp[0], dz = f[j].pos[2] - bp[2];
        float d = sqrtf(dx * dx + dz * dz);
        if (d < COVER_CLEAR_RANGE) return false;
        if (d < COVER_CROWD_RANGE && ++crowd >= COVER_CROWD) return false;
        if (d < COVER_SIGHT_RANGE && !CoverFrom(f[j].pos, bp)) return false;
    }
    return true;
}

static bool CoverSafeAt(int i, const Fighter* f, int n, bool ffa, const Vec3& p)
{
    float q[3] = { p.x, p.y, p.z };
    return CoverSafe(i, f, n, ffa, q);
}

// Walk links from a node; open floor has all eight, spots by walls, ledges and the map's edge fewer
static int OpenSides(const NavMesh* mesh, int node)
{
    int count, walk = 0;
    const NavEdge* e = mesh->EdgesOf(node, count);
    for (int k = 0; k < count; k++)
        if (e[k].type == NAV_WALK) walk++;
    return walk;
}

// A navmesh spot about dist along (dx, dz), turning further off that way when it is closed.
// The spot must end up at least gain further from the enemy than the bot is now, lie on open floor
// rather than past a wall or the map's edge, and with straight set be reachable in a straight line.
static bool RunPoint(const NavMesh* mesh, const float* bp, const float* tp, float dx, float dz, float dist, float gain, Vec3& out,
                     bool straight = false)
{
    if (!mesh || mesh->NodeCount() == 0) return false;
    float l = sqrtf(dx * dx + dz * dz);
    if (!_finite(l) || l < 0.01f) return false;
    dx /= l; dz /= l;
    float ex = bp[0] - tp[0], ez = bp[2] - tp[2];
    float base = sqrtf(ex * ex + ez * ez);
    static const float TURN[] = { 0.0f, 0.52f, 1.05f, 1.57f };
    float side = Rand() % 2 ? 1.0f : -1.0f;
    Vec3 foot = { bp[0], bp[1], bp[2] };
    for (int pass = 0; pass < 2; pass++)
    {
        for (int k = 0; k < 7; k++)
        {
            float a = TURN[(k + 1) / 2] * (k % 2 ? side : -side);
            float c = cosf(a), s = sinf(a);
            float rx = dx * c - dz * s, rz = dx * s + dz * c;
            float d = pass ? dist * 0.6f : dist;
            Vec3 want = { bp[0] + rx * d, bp[1], bp[2] + rz * d };
            int node = mesh->Nearest(want);
            if (node < 0) continue;
            const Vec3& p = mesh->Node(node);
            if (fabsf(p.y - bp[1]) > 300.0f) continue;
            float wx = p.x - want.x, wz = p.z - want.z;
            if (wx * wx + wz * wz > 160.0f * 160.0f) continue;
            if (OpenSides(mesh, node) < (pass ? 5 : 7)) continue;
            float mx = p.x - bp[0], mz = p.z - bp[2];
            if (mx * mx + mz * mz < d * d * 0.16f) continue;
            float qx = p.x - tp[0], qz = p.z - tp[2];
            if (sqrtf(qx * qx + qz * qz) < base + gain) continue;
            if (straight && !NavClear(foot, p)) continue;
            out = p;
            return true;
        }
    }
    return false;
}

// A navmesh spot a short run off, mostly away from or beside the enemy at tp, where crouching hides the bot from it
static bool CoverPoint(const NavMesh* mesh, const float* bp, const float* tp, Vec3& out)
{
    if (!mesh || mesh->NodeCount() == 0) return false;
    float ax = bp[0] - tp[0], az = bp[2] - tp[2];
    float l = sqrtf(ax * ax + az * az);
    if (!_finite(l) || l < 1.0f) return false;
    ax /= l; az /= l;
    static const float TURN[] = { 0.0f, 0.79f, -0.79f, 1.57f, -1.57f };
    static const float DIST[] = { 300.0f, 550.0f, 800.0f };
    for (int r = 0; r < 3; r++)
    {
        for (int k = 0; k < 5; k++)
        {
            float c = cosf(TURN[k]), s = sinf(TURN[k]);
            float rx = ax * c - az * s, rz = ax * s + az * c;
            Vec3 want = { bp[0] + rx * DIST[r], bp[1], bp[2] + rz * DIST[r] };
            int node = mesh->Nearest(want);
            if (node < 0) continue;
            const Vec3& p = mesh->Node(node);
            float wx = p.x - want.x, wz = p.z - want.z;
            if (fabsf(p.y - bp[1]) > 300.0f || wx * wx + wz * wz > 200.0f * 200.0f) continue;
            float q[3] = { p.x, p.y, p.z };
            if (!CoverFrom(tp, q)) continue;
            out = p;
            return true;
        }
    }
    return false;
}

// A navmesh spot by the closest teammate who is not already beside the bot, for regrouping in team rooms
static bool RegroupPoint(int i, const Fighter* f, int n, bool ffa, const NavMesh* mesh, Vec3& out)
{
    if (ffa || !mesh || mesh->NodeCount() == 0 || f[i].key == 0xFF) return false;
    const float* bp = f[i].pos;
    int best = -1;
    float bd = REGROUP_RANGE * REGROUP_RANGE;
    for (int j = 0; j < n; j++)
    {
        if (j == i || !f[j].actor || !f[j].up || f[j].key != f[i].key) continue;
        float dx = f[j].pos[0] - bp[0], dz = f[j].pos[2] - bp[2];
        float d = dx * dx + dz * dz;
        if (d < 400.0f * 400.0f) return false;
        if (d < bd) { bd = d; best = j; }
    }
    if (best < 0) return false;
    int node = mesh->Nearest({ f[best].pos[0], f[best].pos[1], f[best].pos[2] });
    if (node < 0) return false;
    out = mesh->Node(node);
    return true;
}

static void StartPlan(int i, void* bot, int plan, DWORD until)
{
    Move& mv = g_move[i];
    mv.plan = plan;
    mv.planUntil = until;
    if (g_moveNotes < 200)
    {
        g_moveNotes++;
        BOT_LOG("bot %p starts to %s (HP %.0f%%)", bot, PLAN_NAME[plan], HpFrac(bot) * 100.0f);
    }
}

// Walking periods while no enemy is in sight: mostly running when hunting or heading somewhere, less when roaming
static bool PeriodRun(int i, bool hunting, DWORD now)
{
    Move& mv = g_move[i];
    if (Due(now, mv.periodEnd) || mv.periodHunt != hunting)
    {
        mv.periodHunt = hunting;
        mv.periodRun = Chance(hunting ? 0.8f : 0.45f);
        mv.periodEnd = now + (hunting ? 3000 + Rand() % 4000 : 2000 + Rand() % 3000);
    }
    return mv.periodRun;
}

// Starts or ends fast running along the walk direction, only with a straight clear way ahead (room).
// In a fight it sometimes jumps first and starts running in the air, which carries it further.
// Closing in to hit someone (chase) it runs on less SP and a shorter way.
static void RunInput(int i, void* bot, const float* dir, bool run, float room, bool combat, DWORD now, bool& ok, bool chase = false)
{
    Move& mv = g_move[i];
    if (!ok) return;
    int st = ActionId(bot);
    if (run && room < (st == STATE_FASTRUN ? RUN_ROOM_KEEP : chase ? CHASE_RUN_ROOM : RUN_ROOM))
    {
        // A running bot keeps going through a moment's dip in the way ahead, only a lasting one ends the run
        if (st == STATE_FASTRUN && !mv.roomLowAt) mv.roomLowAt = now ? now : 1;
        if (st != STATE_FASTRUN || now - mv.roomLowAt >= RUN_DIP_MS)
        {
            run = false;
            if (st == STATE_FASTRUN)
            {
                mv.runTryAt = now + RUN_RETRY_MS;
                if (mv.runStartAt && now - mv.runStartAt < 600 && g_shortRunNotes < 20)
                {
                    g_shortRunNotes++;
                    BOT_LOG("bot %p run cut short after %lu ms, %.0f way left", bot, now - mv.runStartAt, room);
                }
            }
        }
    }
    else mv.roomLowAt = 0;
    // Out of SP the run ends, as it does for players
    if (run && st == STATE_FASTRUN && BotSp(i, bot, now) <= 0.0f)
    {
        run = false;
        mv.runTryAt = now + 2500;
    }
    if (!run)
    {
        mv.jumpRunAt = 0;
        mv.roomLowAt = 0;
        mv.runStartAt = 0;
        if (st == STATE_FASTRUN) { ok = SendInput(bot, INPUT_FASTRUN_END, (float*)dir); if (ok) ok = SendInput(bot, INPUT_MOVE, (float*)dir); }
        return;
    }
    mv.runAskAt = now;
    if (st == STATE_FASTRUN)
    {
        // Runs the way the path goes and looks that way, not at an enemy off to the side
        g_aim[i].at = 0;
        FaceDir(bot, dir);
        return;
    }
    if (mv.jumpRunAt)
    {
        if (Airborne(st))
        {
            mv.jumpRunAt = 0;
            g_aim[i].at = 0;
            FaceDir(bot, dir);
            ok = SendInput(bot, INPUT_FASTRUN, (float*)dir);
            if (g_runNotes < 20) { g_runNotes++; NoteMove(i, bot, "jump run", now); }
        }
        else if (now - mv.jumpRunAt > 400) mv.jumpRunAt = 0;
        return;
    }
    if ((st != STATE_NORMAL && st != STATE_MOVING) || !Due(now, mv.runTryAt)) return;
    bool getAway = mv.plan == PLAN_FLEE || mv.plan == PLAN_BOMB || mv.plan == PLAN_REGROUP || mv.plan == PLAN_COVER ||
                   SpawnEscaping(i, now);
    if (!EnoughSp(i, bot, getAway ? RUN_START_SP : chase ? CHASE_RUN_SP : RUN_WANT_SP, now)) { mv.runTryAt = now + 1500; return; }
    mv.runTryAt = now + 400;
    g_aim[i].at = 0;
    FaceDir(bot, dir);
    // The vital shock only works on the ground, so its holder runs in without jumping
    int hs = HeldSlot(bot);
    bool vital = hs >= 0 && g_kit[i].style[hs] == MS_VITAL;
    if (combat && !(chase && vital) && room >= JUMP_RUN_ROOM && Chance(0.25f))
    {
        mv.jumpRunAt = now ? now : 1;
        ok = SendInput(bot, INPUT_JUMP, (float*)dir);
        return;
    }
    ok = SendInput(bot, INPUT_FASTRUN, (float*)dir);
    mv.runStartAt = now ? now : 1;
    if (g_runNotes < 20) { g_runNotes++; NoteMove(i, bot, "fast run", now); }
}

// Steps sideways to the target while a strafe lasts
static bool Strafe(int i, void* bot, const float* bp, const float* tp, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    if (Due(now, mv.strafeUntil)) return false;
    float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
    float l = sqrtf(dx * dx + dz * dz);
    if (l < 1.0f) return false;
    float d[3] = { -dz / l * mv.strafeSide, 0.0f, dx / l * mv.strafeSide };
    if (WallAt(bp, d[0], d[2], 100.0f) || DropAt(bp, d[0], d[2], 200.0f)) { mv.strafeSide = -mv.strafeSide; d[0] = -d[0]; d[2] = -d[2]; }
    if (DropAt(bp, d[0], d[2], 200.0f)) { mv.strafeUntil = now; return false; }
    ok = SendInput(bot, INPUT_MOVE, d);
    return true;
}

// Lets go of whatever the bot was doing so it can dodge
static void DropActions(int i, void* bot, DWORD now)
{
    if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
    else if (g_melee[i].move != MV_NONE) EndMove(i, bot, now, true);
    g_botNav[i].walking = false;
}

// Faces the threat and dodges to a random side of it
static void Dodge(int i, void* bot, const float* face, const char* what, float cost, DWORD now, bool& ok)
{
    float d[3] = { face[0], 0.0f, face[2] };
    int side = DodgeSide(bot, d);
    g_move[i].dodgeAt = now + 1200 + Rand() % 800;
    if (!side) return;
    FaceDir(bot, d);
    NoteMove(i, bot, what, now);
    ok = SendInput(bot, side, d);
    SpendSp(i, bot, cost, now);
}

// Jumps in place, the dodge follows once it is in the air
static void JumpDodge(int i, void* bot, const float* face, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    float zero[3] = { 0, 0, 0 };
    int side = DodgeSide(bot, face);
    mv.dodgeAt = now + 1400 + Rand() % 800;
    if (!side) return;
    mv.jd = 1;
    mv.jdAt = now;
    mv.jdCmd = side;
    mv.jdFace[0] = face[0]; mv.jdFace[1] = 0.0f; mv.jdFace[2] = face[2];
    FaceDir(bot, mv.jdFace);
    ok = SendInput(bot, INPUT_JUMP, zero);
}

// What hit a bot: melee or a shot, from where
static void NoteHurt(int i, void* bot, uint32_t from)
{
    Move& mv = g_move[i];
    DWORD now = GetTickCount();
    float bp[3];
    if (!GetPos(bot, bp)) return;
    void* att = FindActorById(from, 0);
    float ap[3];
    mv.hurtMelee = false;
    mv.hurtDist = 0.0f;
    memcpy(mv.hurtFrom, bp, 12);
    if (att && GetPos(att, ap))
    {
        float dx = ap[0] - bp[0], dz = ap[2] - bp[2];
        mv.hurtDist = sqrtf(dx * dx + dz * dz);
        int kind = AttackKind(att, ActionId(att));
        mv.hurtMelee = kind == 1 || (kind == 0 && mv.hurtDist < 300.0f);
        memcpy(mv.hurtFrom, ap, 12);
    }
    mv.hurtAt = now ? now : 1;
    if (ActionId(bot) == STATE_STUN) mv.stunHitAt = mv.hurtAt;
}

// Another fighter right over or under this one
static const float CROWD_REACH = 70.0f;
static const DWORD CROWD_MS = 300;
static int Overlapping(int i, const Fighter* f, int n)
{
    const float* p = f[i].pos;
    int best = -1;
    float bestD = CROWD_REACH * CROWD_REACH;
    for (int j = 0; j < n; j++)
    {
        if (j == i || !f[j].actor || !f[j].up) continue;
        float dx = f[j].pos[0] - p[0], dz = f[j].pos[2] - p[2], dy = fabsf(p[1] - f[j].pos[1]);
        float d = dx * dx + dz * dz;
        if (d >= bestD || dy < 40.0f || dy > 260.0f) continue;
        best = j;
        bestD = d;
    }
    return best;
}

// Fighting on top of or under someone: dodges clear of them, walks off without the SP for it
static bool CrowdDodge(int i, void* bot, const Fighter* f, int n, DWORD now, bool& ok)
{
    Unstick& u = g_unstick[i];
    bool combat = g_target[i] || g_swing[i].kind != SWING_NONE || g_melee[i].move != MV_NONE;
    int other = combat && !u.offUntil ? Overlapping(i, f, n) : -1;
    if (other < 0) { u.crowdSince = 0; return false; }
    if (!u.crowdSince) { u.crowdSince = now; return false; }
    if (now - u.crowdSince < CROWD_MS || !Due(now, u.crowdAt)) return false;
    int st = ActionId(bot);
    if (st == STATE_AIRBORNE) return false;
    const float* p = f[i].pos;
    float ax = p[0] - f[other].pos[0], az = p[2] - f[other].pos[2];
    float len = sqrtf(ax * ax + az * az);
    float a = len < 5.0f ? (Rand() % 6283) / 1000.0f : atan2f(az, ax);
    // Straight away first, then either side
    float turns[3] = { 0.0f, 1.57f, -1.57f }, dir[3] = { cosf(a), 0.0f, sinf(a) };
    bool clear = false;
    for (int k = 0; k < 3 && !clear; k++)
    {
        float x = cosf(a + turns[k]), z = sinf(a + turns[k]);
        if (DropAt(p, x, z, DODGE_REACH)) continue;
        dir[0] = x; dir[2] = z;
        clear = true;
    }
    DropActions(i, bot, now);
    g_aim[i].at = 0;
    u.crowdSince = 0;
    u.crowdAt = now + 900;
    const char* where = p[1] > f[other].pos[1] ? "on top of" : "under";
    if (clear && (st == STATE_NORMAL || st == STATE_MOVING) && EnoughSp(i, bot, DODGE_SP, now))
    {
        // A left dodge moves to the left of where the actor faces
        float face[3] = { dir[2], 0.0f, -dir[0] };
        FaceDir(bot, face);
        NoteMove(i, bot, "dodge clear of a stacked fighter", now);
        ok = SendInput(bot, INPUT_DODGE_LEFT, face);
        SpendSp(i, bot, DODGE_SP, now);
        g_move[i].dodgeAt = now + 1200 + Rand() % 800;
        BOT_LOG("bot %p fighting %s %p, dodging clear", bot, where, f[other].actor);
        return true;
    }
    memcpy(u.offDir, dir, sizeof(dir));
    u.offUntil = now + 700;
    u.jumpAt = now;
    g_botNav[i] = BotNavState();
    BOT_LOG("bot %p fighting %s %p, walking clear", bot, where, f[other].actor);
    StepOff(i, bot, f, n, now);
    return true;
}

// Reacts to danger before anything else: breaks out of stuns, dodges melee, crouches behind cover,
// runs aside or strafes when shot, and carries on jump dodges, wall jumps and crouching.
// True when it took the bot's turn.
static bool Evade(int i, void* bot, const Fighter* f, int n, bool ffa, const NavMesh* mesh, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    const float* bp = f[i].pos;
    int st = ActionId(bot);
    float zero[3] = { 0, 0, 0 };
    CheckNote(i, bot, now);

    // Fast running nothing asked for lately ends
    if (st == STATE_FASTRUN && now - mv.runAskAt > 250 && !mv.wj)
    {
        ok = SendInput(bot, INPUT_FASTRUN_END, zero);
        return false;
    }

    // Stunned in melee: a dodge breaks out of it for 90 SP
    if (st == STATE_STUN)
    {
        if (!mv.stunAt) { mv.stunAt = now ? now : 1; mv.stunStep = 0; mv.stunRollAt = now + 150 + Rand() % 200; }
        if (mv.stunStep == 1 && mv.stunHitAt && (int)(mv.stunHitAt - mv.stunRolledAt) > 0)
        {
            mv.stunStep = 2;
            mv.stunRollAt = now + 100 + Rand() % 150;
        }
        if ((mv.stunStep == 0 || mv.stunStep == 2) && Due(now, mv.stunRollAt))
        {
            mv.stunStep = mv.stunStep == 0 ? 1 : 3;
            mv.stunRolledAt = now;
            int j = NearestEnemy(i, f, n, ffa, 300.0f);
            bool hitDuring = mv.stunHitAt && (int)(mv.stunHitAt - mv.stunAt) > 100;
            float p = j >= 0 ? 0.4f + (hitDuring ? 0.2f : 0.0f) : 0.0f;
            if (j >= 0 && Chance(p) && EnoughSp(i, bot, STUN_BREAK_SP, now))
            {
                float d[3];
                MeleeDir(bp, f[j].pos, d);
                if (d[0] == 0.0f && d[2] == 0.0f) d[0] = 1.0f;
                DropActions(i, bot, now);
                Dodge(i, bot, d, "stun break dodge", STUN_BREAK_SP, now, ok);
                return true;
            }
        }
        return false;
    }
    mv.stunAt = 0;

    if (mv.jd)
    {
        if (Airborne(st))
        {
            mv.jd = 0;
            FaceDir(bot, mv.jdFace);
            NoteMove(i, bot, "jump dodge", now);
            ok = SendInput(bot, mv.jdCmd, mv.jdFace);
            SpendSp(i, bot, DODGE_SP, now);
        }
        else if (now - mv.jdAt > 400)
        {
            // The jump did not take: dodges from where it is
            mv.jd = 0;
            if (g_moveNotes < 200) { g_moveNotes++; BOT_LOG("bot %p jump for a jump dodge did not take (state %d)", bot, st); }
            FaceDir(bot, mv.jdFace);
            NoteMove(i, bot, "dodge after a failed jump", now);
            ok = SendInput(bot, mv.jdCmd, mv.jdFace);
            SpendSp(i, bot, DODGE_SP, now);
        }
        return true;
    }

    // Wall jump: jumps at the wall, kicks off it once in the air against it
    if (mv.wj)
    {
        DWORD t = now - mv.wjAt;
        bool air = Airborne(st);
        if (mv.wj == 1)
        {
            FaceDir(bot, mv.wjDir);
            if (air && t >= 100 && (t >= mv.wjDelay || WallAt(bp, mv.wjDir[0], mv.wjDir[2], 70.0f)))
            {
                ok = SendInput(bot, INPUT_JUMP, mv.wjDir);
                SpendSp(i, bot, WALL_JUMP_SP, now);
                mv.wj = 2;
                mv.wjAt = now;
                memcpy(mv.wjFrom, bp, 12);
                NoteMove(i, bot, "wall jump kick", now);
            }
            else if ((!air && t > 300) || t > 700)
            {
                mv.wj = 0;
                mv.wjNav = false;
                if (g_moveNotes < 200) { g_moveNotes++; BOT_LOG("bot %p wall jump gave up before the kick (state %d)", bot, st); }
            }
            else ok = SendInput(bot, INPUT_MOVE, mv.wjDir);
        }
        else if (t > (mv.wjNav ? 1200u : 900u) || (!air && t > 200))
        {
            mv.wj = 0;
            float dx = bp[0] - mv.wjFrom[0], dz = bp[2] - mv.wjFrom[2];
            if (g_moveNotes < 200)
            {
                g_moveNotes++;
                BOT_LOG("bot %p wall jump%s ended (state %d), moved %.0f across and %.0f up from the kick", bot,
                        mv.wjNav ? " along its path" : "", st, sqrtf(dx * dx + dz * dz), bp[1] - mv.wjFrom[1]);
            }
            mv.wjNav = false;
        }
        else if (mv.wjNav && air && t >= 100)
        {
            // Steers on toward the ledge it kicked off for
            float d[3] = { mv.wjLand[0] - bp[0], 0.0f, mv.wjLand[2] - bp[2] };
            float dl = sqrtf(d[0] * d[0] + d[2] * d[2]);
            if (dl > 20.0f)
            {
                d[0] /= dl; d[2] /= dl;
                FaceDir(bot, d);
                ok = SendInput(bot, INPUT_MOVE, d);
            }
        }
        return true;
    }

    // Crouched behind cover, more likely to come out the longer it stays
    if (mv.sit)
    {
        DWORD t = now - mv.sitAt;
        g_botNav[i].walking = false;
        if (mv.sit == 1)
        {
            if (st == STATE_NORMAL || st == STATE_MOVING || st == STATE_FASTRUN)
            {
                ok = SendInput(bot, INPUT_SIT, zero);
                mv.sit = 2;
                mv.sitAt = now;
                mv.sitCheckAt = now + 1000;
                NoteMove(i, bot, "crouch behind cover", now);
            }
            else if (t > 500) mv.sit = 0;
            return mv.sit != 0;
        }
        if (st != STATE_SIT && t > 400) { mv.sit = 0; mv.sitCool = now + 3000; return false; }
        float d[3];
        if (DirTo(bp, { mv.sitFrom[0], mv.sitFrom[1], mv.sitFrom[2] }, d)) FaceDir(bot, d);
        // Leaves once enemies come close, cover stops hiding it, or it is hit there
        bool leave = NearestEnemy(i, f, n, ffa, COVER_CLEAR_RANGE) >= 0 || (int)(mv.hurtAt - mv.sitAt) > 0 || t >= 5500;
        if (!leave && Due(now, mv.sitCheckAt))
        {
            mv.sitCheckAt = now + 250;
            leave = !CoverSafe(i, f, n, ffa, bp) || Chance(t < 2500 ? 0.08f : t < 4000 ? 0.25f : 0.5f);
        }
        if (leave)
        {
            ok = SendInput(bot, INPUT_SIT_END, zero);
            mv.sit = 0;
            mv.sitCool = now + 4000 + Rand() % 2000;
            g_nextAttack[i] = now;
            g_sense[i].checkAt = 0;
            NoteMove(i, bot, "leave cover", now);
        }
        return true;
    }

    // Melee: an enemy close by starting an attack, or a melee hit landing, may be dodged, more so when low.
    // Being hit it rather jumps and dodges in the air.
    bool ground = st == STATE_NORMAL || st == STATE_MOVING || st == STATE_FASTRUN;
    bool air = Airborne(st);
    bool hurt = st >= 16 && st <= 18;
    float hp = -1.0f;
    if ((ground || air || hurt) && Due(now, mv.dodgeAt))
    {
        int j = NearestEnemy(i, f, n, ffa, DODGE_RANGE);
        float p = 0.0f;
        bool beingHit = false;
        if (j >= 0)
        {
            int ast = ActionId(f[j].actor);
            if (AttackKind(f[j].actor, ast) == 1 && (f[j].actor != mv.atkActor || ast != mv.atkState)) p = 0.22f;
            mv.atkActor = f[j].actor;
            mv.atkState = ast;
        }
        if (mv.hurtMelee && mv.hurtAt && mv.hurtAt != mv.hurtDodged && now - mv.hurtAt < 400)
        {
            mv.hurtDodged = mv.hurtAt;
            if (p < 0.4f) p = 0.4f;
            beingHit = true;
        }
        if (p > 0.0f)
        {
            hp = HpFrac(bot);
            p *= 1.0f + 1.2f * (1.0f - hp);
            if (mv.plan == PLAN_RUSH) p *= 0.6f;
            else if (hp <= GUARD_HP_SHARE) p *= 1.3f;
            if (p > 0.85f) p = 0.85f;
            if (Chance(p) && EnoughSp(i, bot, DODGE_SP, now))
            {
                float d[3];
                MeleeDir(bp, j >= 0 ? f[j].pos : mv.hurtFrom, d);
                if (d[0] == 0.0f && d[2] == 0.0f && !AimFlat(i, now, d)) { d[0] = 1.0f; d[1] = d[2] = 0.0f; }
                DropActions(i, bot, now);
                bool jumped = false;
                if (air) Dodge(i, bot, d, "air dodge", DODGE_SP, now, ok);
                else if (Chance(beingHit || hurt ? 0.65f : 0.3f)) { JumpDodge(i, bot, d, now, ok); jumped = true; }
                else Dodge(i, bot, d, "melee dodge", DODGE_SP, now, ok);
                // Mostly strikes back once out of the attack when going all in, now and then otherwise
                if (Chance(mv.plan == PLAN_RUSH ? 0.8f : 0.3f))
                {
                    mv.counterAt = now + (jumped || air ? 450 : 250);
                    mv.counterUntil = mv.counterAt + 1200;
                }
                return true;
            }
        }
    }

    // Shot: crouches behind cover from far off shooters, otherwise runs aside, strafes or dodges, then mostly
    // fires straight back unless it holds a close range gun or one that spins up. Careful bots dodge more, and
    // may dodge while running off too.
    bool firing = g_swing[i].kind == SWING_FIRE;
    bool away = mv.plan == PLAN_FLEE || mv.plan == PLAN_RETREAT || mv.plan == PLAN_REGROUP || mv.plan == PLAN_COVER;
    // Treat a visible enemy's started attack like a hit, to dodge before the shot lands
    if ((ground || firing) && Due(now, mv.preAt))
    {
        mv.preAt = now + 400 + Rand() % 300;
        int j = NearestEnemy(i, f, n, ffa, 1800.0f);
        if (j >= 0 && AttackKind(f[j].actor, ActionId(f[j].actor)) == 2 &&
            InSight(i, bp, f[j].pos, f[j].actor, now) && mv.hurtAt != now)
        {
            memcpy(mv.hurtFrom, f[j].pos, 12);
            mv.hurtAt = now ? now : 1;
            mv.hurtMelee = false;
        }
    }
    if (mv.hurtAt && !mv.hurtMelee && mv.hurtAt != mv.hurtReacted && now - mv.hurtAt < 500 &&
        Due(now, mv.gunReactAt) && (mv.plan == PLAN_NONE || away) && (ground || firing))
    {
        mv.hurtReacted = mv.hurtAt;
        mv.gunReactAt = now + 1500 + Rand() % 1000;
        if (hp < 0.0f) hp = HpFrac(bot);
        bool guard = hp <= GUARD_HP_SHARE;
        float k = guard ? (GUARD_HP_SHARE - hp) / GUARD_HP_SHARE : 0.0f;
        float d[3];
        MeleeDir(bp, mv.hurtFrom, d);
        bool canDodge = (d[0] != 0.0f || d[2] != 0.0f) && Due(now, mv.dodgeAt) && EnoughSp(i, bot, DODGE_SP, now);
        if (away)
        {
            if (canDodge && Chance(0.25f + 0.3f * k))
            {
                DropActions(i, bot, now);
                Dodge(i, bot, d, "gunfire dodge on the run", DODGE_SP, now, ok);
                return true;
            }
            return false;
        }
        if (mv.hurtDist > COVER_RANGE && Due(now, mv.sitCool) && Chance(0.25f + (guard ? 0.25f : 0.0f)) &&
            CoverFrom(mv.hurtFrom, bp) && CoverSafe(i, f, n, ffa, bp))
        {
            if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
            mv.sit = 1;
            mv.sitAt = now;
            memcpy(mv.sitFrom, mv.hurtFrom, 12);
            g_botNav[i].walking = false;
            return true;
        }
        // Careful bots get out of the line of fire more and stand to trade shots less
        float w[4] = { guard ? 16.0f + 26.0f * k : 14.0f, guard ? 40.0f : 33.0f, 40.0f, guard ? 6.0f : 12.0f };
        int r = PickWeighted(w, 4);
        float ax = mv.hurtFrom[0] - bp[0], az = mv.hurtFrom[2] - bp[2];
        float side = Rand() % 2 ? 1.0f : -1.0f;
        if (r == 0 && canDodge)
        {
            DropActions(i, bot, now);
            Dodge(i, bot, d, "gunfire dodge", DODGE_SP, now, ok);
            int hs = HeldSlot(bot);
            const WeaponInfo* hw = hs >= 0 ? &g_kit[i].w[hs] : 0;
            bool back = hw && IsGun(*hw) && !hw->hold && !hw->bomb && hw->range > 1000.0f;
            if (back && Chance(0.85f))
            {
                mv.counterAt = now + 300;
                mv.counterUntil = mv.counterAt + 1200;
            }
            return true;
        }
        if (r == 1 && RunPoint(mesh, bp, mv.hurtFrom, -az * side, ax * side, 350.0f + Rand() % 200, -150.0f, mv.goal, true))
        {
            if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
            StartPlan(i, bot, PLAN_BURST, now + 800 + Rand() % 700);
            return false;
        }
        if (r != 3) { mv.strafeUntil = now + 600 + Rand() % 600; mv.strafeSide = side; }
    }
    return false;
}

// Jumps along dir at a wall; Evade kicks off it once in the air against it
static void StartWallJump(int i, void* bot, const float* dir, DWORD delay, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    mv.wj = 1;
    mv.wjAt = now;
    mv.wjDelay = delay;
    mv.wjNav = false;
    mv.wjDir[0] = dir[0]; mv.wjDir[1] = 0.0f; mv.wjDir[2] = dir[2];
    FaceDir(bot, mv.wjDir);
    ok = SendInput(bot, INPUT_MOVE, mv.wjDir);
    if (ok) ok = SendInput(bot, INPUT_JUMP, mv.wjDir);
    g_botNav[i].walking = true;
}

// With an enemy closing in while the bot wants distance, or now and then to get at one, a wall behind
// the bot is jumped off over toward the enemy. True when it started one.
static bool TryWallJump(int i, void* bot, const Fighter* f, int t, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    if (!Due(now, mv.wallRollAt)) return false;
    int st = ActionId(bot);
    if (st != STATE_NORMAL && st != STATE_MOVING && st != STATE_FASTRUN) return false;
    const float* bp = f[i].pos;
    const float* tp = f[t].pos;
    float ax = bp[0] - tp[0], az = bp[2] - tp[2];
    float len = sqrtf(ax * ax + az * az);
    if (len < 1.0f || len > 900.0f || fabsf(tp[1] - bp[1]) > 250.0f) return false;
    ax /= len; az /= len;
    int hs = HeldSlot(bot);
    WeaponInfo wi = hs >= 0 ? g_kit[i].w[hs] : WeaponInfo{ WC_NONE, 0.0f, false, false };
    float p = 0.0f;
    if (len < 500.0f)
    {
        bool away = mv.plan == PLAN_FLEE || mv.plan == PLAN_RETREAT || (wi.cls > WC_MELEE && Sniping(wi)) ||
                    (HpFrac(bot) <= GUARD_HP_SHARE && mv.plan != PLAN_RUSH);
        bool closing = len < 300.0f || TargetAway(i, bp, tp) < -100.0f;
        if (away && closing) p = 0.35f;
    }
    if (p == 0.0f && len >= 350.0f && (wi.cls == WC_MELEE || mv.plan == PLAN_RUSH)) p = 0.05f;
    if (p == 0.0f) return false;
    mv.wallRollAt = now + 2000;
    if (!Chance(p) || !WallAt(bp, ax, az, 140.0f) || !EnoughSp(i, bot, WALL_JUMP_SP, now)) return false;
    float dir[3] = { ax, 0.0f, az };
    StartWallJump(i, bot, dir, 180 + Rand() % 150, now, ok);
    if (g_moveNotes < 200)
    {
        g_moveNotes++;
        BOT_LOG("bot %p wall jump %s, enemy %.0f away", bot, p > 0.1f ? "to get away" : "to get at it", len);
    }
    return true;
}

// A hurt bot calls its teammates close by: all of them know the enemy it fights, and those not busy
// fighting or hurt themselves mostly come running to it
static void CallHelp(int i, void* bot, const Fighter* f, int n, int t, float hp, DWORD now)
{
    if (f[i].key == 0xFF) return;
    uint32_t foe = ActorLo(f[t].actor);
    int coming = 0;
    for (int k = 0; k < MAX_BOTS; k++)
    {
        if (k == i || !g_bots[k] || !f[k].up || f[k].key != f[i].key) continue;
        float dx = f[k].pos[0] - f[i].pos[0], dy = fabsf(f[k].pos[1] - f[i].pos[1]), dz = f[k].pos[2] - f[i].pos[2];
        if (sqrtf(dx * dx + dz * dz) + dy > HELP_RANGE) continue;
        Team& tk = g_team[k];
        tk.foeLo = foe;
        tk.foeUntil = now + 8000;
        Sense& s = g_sense[k];
        const Move& mk = g_move[k];
        bool fighting = g_target[k] && s.visible;
        bool hurt = mk.hurtAt && now - mk.hurtAt < HURT_BUSY_MS;
        if (fighting || hurt || mk.plan != PLAN_NONE || !Chance(0.75f)) continue;
        g_target[k] = 0;
        memcpy(s.noise, f[i].pos, 12);
        s.noiseAt = now;
        s.noiseGoal = true;
        s.lookEnd = 0;
        tk.helpUntil = now + INVESTIGATE_MS;
        tk.lead = 0;
        coming++;
    }
    if (g_teamNotes < 150)
    {
        g_teamNotes++;
        BOT_LOG("bot %p calls for help at HP %.0f%%, %d coming", bot, hp * 100.0f, coming);
    }
}

// Teamplay in a fight: under HELP_HP calls for help now and then, more often the lower it gets. Under
// ESCAPE_HP it more and more often gets away for a while, to cover, its team or just off. Up close with
// a teammate on the same enemy and not under fire it may rush it down. True when it started running off.
static bool TeamMoves(int i, void* bot, const Fighter* f, int n, int t, float len, bool gun, const NavMesh* mesh, DWORD now)
{
    if (!g_teamPlay) return false;
    Move& mv = g_move[i];
    Team& tm = g_team[i];
    const float* bp = f[i].pos;
    const float* tp = f[t].pos;
    float hp = HpFrac(bot);
    if (hp < HELP_HP && Due(now, tm.helpRollAt))
    {
        tm.helpRollAt = now + 2500 + Rand() % 1500;
        if (Chance(hp < 0.15f ? 0.6f : hp < 0.35f ? 0.4f : 0.2f)) CallHelp(i, bot, f, n, t, hp, now);
    }
    if (mv.plan != PLAN_NONE) return false;
    if (hp < ESCAPE_HP && Due(now, tm.escapeRollAt))
    {
        tm.escapeRollAt = now + 2500 + Rand() % 1000;
        if (Chance(0.12f + 0.4f * (ESCAPE_HP - hp) / ESCAPE_HP))
        {
            float ax = bp[0] - tp[0], az = bp[2] - tp[2];
            Vec3 spot[3];
            float w[3] = { gun ? 1.0f : 0.4f, 1.5f, 1.0f };
            if (!Due(now, mv.sitCool) || !CoverPoint(mesh, bp, tp, spot[0]) || !CoverSafeAt(i, f, n, false, spot[0])) w[0] = 0.0f;
            if (!RegroupPoint(i, f, n, false, mesh, spot[1])) w[1] = 0.0f;
            if (!RunPoint(mesh, bp, tp, ax, az, 1000.0f + Rand() % 500, 350.0f, spot[2])) w[2] = 0.0f;
            int pick = PickWeighted(w, 3);
            if (pick >= 0)
            {
                if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
                mv.goal = spot[pick];
                if (pick == 0)
                {
                    memcpy(mv.sitFrom, tp, 12);
                    StartPlan(i, bot, PLAN_COVER, now + 3000 + Rand() % 1500);
                }
                else if (pick == 1) StartPlan(i, bot, PLAN_REGROUP, now + 4000 + Rand() % 2000);
                else StartPlan(i, bot, PLAN_FLEE, now + 3500 + Rand() % 2000);
                return true;
            }
        }
    }
    bool calm = !mv.hurtAt || now - mv.hurtAt >= HURT_BUSY_MS;
    if (calm && hp > 0.3f && len < 700.0f && Due(now, tm.rushRollAt) && Backed(i, f, n, t))
    {
        tm.rushRollAt = now + 2000 + Rand() % 1500;
        int held = HeldSlot(bot);
        bool close = HoldsMelee(bot) || len < 450.0f;
        if (close && RageSlot(i, len, held) >= 0 && Chance(0.35f))
        {
            if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
            if (g_teamNotes < 150)
            {
                g_teamNotes++;
                BOT_LOG("bot %p rushes down the enemy a teammate fights", bot);
            }
            StartPlan(i, bot, PLAN_RUSH, now + 2000 + Rand() % 1500);
        }
    }
    return false;
}

// Out of a fight in team rooms a bot now and then follows a player close by for a while, or when hurt
// sticks with its nearest teammate. Keeps beside and a little off its leader, each bot its own side,
// and waits there once close. True while it follows, with stay set while it waits.
static bool TeamFollow(int i, void* bot, const Fighter* f, int n, DWORD now, Vec3& goal, bool& stay, bool& run)
{
    Team& tm = g_team[i];
    if (!g_teamPlay || f[i].key == 0xFF) { tm.lead = 0; return false; }
    const float* bp = f[i].pos;
    int lead = -1;
    if (tm.lead && !Due(now, tm.followUntil))
        for (int j = 0; j < n; j++)
            if (j != i && f[j].actor == tm.lead && f[j].up && f[j].key == f[i].key) lead = j;
    if (lead >= 0)
    {
        float dx = f[lead].pos[0] - bp[0], dz = f[lead].pos[2] - bp[2];
        if (dx * dx + dz * dz > FOLLOW_LOSE * FOLLOW_LOSE) lead = -1;
    }
    if (tm.lead && lead < 0)
    {
        tm.lead = 0;
        tm.followRollAt = now + 6000 + Rand() % 6000;
        if (g_teamNotes < 150)
        {
            g_teamNotes++;
            BOT_LOG("bot %p stops following", bot);
        }
    }
    if (lead < 0 && Due(now, tm.followRollAt))
    {
        tm.followRollAt = now + 5000 + Rand() % 4000;
        float hp = HpFrac(bot);
        int best = -1;
        float bc = 1e9f;
        for (int j = 0; j < n; j++)
        {
            if (j == i || !f[j].actor || !f[j].up || f[j].key != f[i].key) continue;
            bool human = j >= MAX_BOTS;
            float dx = f[j].pos[0] - bp[0], dy = fabsf(f[j].pos[1] - bp[1]), dz = f[j].pos[2] - bp[2];
            float d = sqrtf(dx * dx + dz * dz) + dy;
            if (human ? d > FOLLOW_RANGE : (hp >= STICK_HP || d > REGROUP_RANGE)) continue;
            float c = human ? d * 0.5f : d;
            if (c < bc) { bc = c; best = j; }
        }
        if (best >= 0)
        {
            bool human = best >= MAX_BOTS;
            float p = human ? 0.25f : 0.2f + 0.5f * (STICK_HP - hp) / STICK_HP;
            if (Chance(p))
            {
                lead = best;
                tm.lead = f[best].actor;
                tm.followUntil = now + (human ? 10000 + Rand() % 15000 : 6000 + Rand() % 5000);
                if (g_teamNotes < 150)
                {
                    g_teamNotes++;
                    BOT_LOG("bot %p %s %p for a while", bot, human ? "follows player" : "sticks with teammate", tm.lead);
                }
            }
        }
    }
    if (lead < 0) return false;
    const float* lp = f[lead].pos;
    float a = i * 2.4f;
    goal = { lp[0] + cosf(a) * 200.0f, lp[1], lp[2] + sinf(a) * 200.0f };
    float dx = lp[0] - bp[0], dz = lp[2] - bp[2];
    float d = sqrtf(dx * dx + dz * dz);
    stay = d < 350.0f && fabsf(lp[1] - bp[1]) < 250.0f;
    run = d > 700.0f;
    return true;
}

// At or under GUARD_HP_SHARE the bot turns careful. Close or at middle range with a melee weapon or a short
// range gun it may go all in for a while, rarely at first and mostly once under ALL_IN_HP_SHARE; healthy it
// rarely does so too at middle or close range. Otherwise it
// may get to cover, regroup with its team or run off; sniping or far off it never goes all in and does these
// more. A careful gunner backs off from a melee fighter, and holding a long range gun with the enemy too close
// it may back off to keep its distance. True when it started running off.
static const float CROWD_RUN_RANGE = 1000.0f;
static const int   CROWD_RUN_FOES = 3;
static bool PlanMoves(int i, void* bot, const Fighter* f, int n, bool ffa, int t, float len, const WeaponInfo& wi, bool gun,
                      const NavMesh* mesh, DWORD now)
{
    Move& mv = g_move[i];
    if (mv.plan != PLAN_NONE) return false;
    const float* bp = f[i].pos;
    const float* tp = f[t].pos;
    float ax = bp[0] - tp[0], az = bp[2] - tp[2];
    float hp = HpFrac(bot);
    bool sniping = gun && Sniping(wi);
    // Gun Game bots put kills first: they hold their ground and go all in more, and run off less
    float shy = g_ggOn ? 0.6f : 1.0f, bold = g_ggOn ? 1.3f : 1.0f;
    // Outnumbered by a crowd of enemies close by it rarely gets away from them, a little more often
    // once under ESCAPE_HP
    if (Due(now, mv.crowdRollAt))
    {
        mv.crowdRollAt = now + 4000 + Rand() % 2000;
        int foes = 0, mates = 0;
        float cx = 0.0f, cz = 0.0f;
        for (int j = 0; j < n; j++)
        {
            if (j == i || !f[j].actor || !f[j].up) continue;
            float dx = f[j].pos[0] - bp[0], dy = fabsf(f[j].pos[1] - bp[1]), dz = f[j].pos[2] - bp[2];
            if (sqrtf(dx * dx + dz * dz) + dy > CROWD_RUN_RANGE) continue;
            if (!IsEnemy(f, i, j, ffa)) { mates++; continue; }
            foes++;
            cx += f[j].pos[0];
            cz += f[j].pos[2];
        }
        if (foes >= CROWD_RUN_FOES && foes > mates + 1)
        {
            float p = hp < ESCAPE_HP ? 0.06f + 0.12f * (ESCAPE_HP - hp) / ESCAPE_HP : 0.03f;
            float c[3] = { cx / foes, bp[1], cz / foes };
            if (Chance(p * shy) && RunPoint(mesh, bp, c, bp[0] - c[0], bp[2] - c[2], 1000.0f + Rand() % 500, 350.0f, mv.goal))
            {
                if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
                if (g_moveNotes < 200)
                {
                    g_moveNotes++;
                    BOT_LOG("bot %p runs from a crowd of %d at HP %.0f%%", bot, foes, hp * 100.0f);
                }
                StartPlan(i, bot, PLAN_FLEE, now + 3500 + Rand() % 2000);
                return true;
            }
        }
    }
    // Healthy and up close or at middle range it now and then goes all in too, more so the closer it is
    if (hp > GUARD_HP_SHARE && !sniping && len < BERSERK_RANGE && Due(now, mv.rageRollAt))
    {
        mv.rageRollAt = now + 3500 + Rand() % 2500;
        float p = 0.05f + 0.08f * (1.0f - len / BERSERK_RANGE);
        if (RageSlot(i, len, HeldSlot(bot)) >= 0 && Chance(p * bold))
        {
            if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
            StartPlan(i, bot, PLAN_RUSH, now + 2500 + Rand() % 2000);
            return false;
        }
    }
    if (hp <= GUARD_HP_SHARE && Due(now, mv.lowRollAt))
    {
        bool allIn = hp < ALL_IN_HP_SHARE;
        mv.lowRollAt = now + (allIn ? 1500 + Rand() % 1000 : 3000 + Rand() % 2000);
        float k = (GUARD_HP_SHARE - hp) / GUARD_HP_SHARE;
        bool longRange = sniping || len > BERSERK_RANGE;
        if (!longRange && RageSlot(i, len, HeldSlot(bot)) >= 0)
        {
            float p = allIn ? 0.55f + 0.4f * (ALL_IN_HP_SHARE - hp) / ALL_IN_HP_SHARE : 0.08f + 0.14f * k;
            if (Chance(fminf(p * bold, 0.95f)))
            {
                if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
                StartPlan(i, bot, PLAN_RUSH, now + (allIn ? 4500 + Rand() % 2500 : 2500 + Rand() % 1500));
                return false;
            }
        }
        if (Chance(shy * (longRange ? 0.6f + 0.3f * k : 0.3f + 0.5f * k)))
        {
            if (longRange && Due(now, mv.sitCool) && CoverPoint(mesh, bp, tp, mv.goal) && CoverSafeAt(i, f, n, ffa, mv.goal))
            {
                memcpy(mv.sitFrom, tp, 12);
                StartPlan(i, bot, PLAN_COVER, now + 3000 + Rand() % 1500);
                return true;
            }
            if ((longRange || Chance(0.5f)) && RegroupPoint(i, f, n, ffa, mesh, mv.goal))
            {
                StartPlan(i, bot, PLAN_REGROUP, now + 4000 + Rand() % 2000);
                return true;
            }
            if (len < 1800.0f && RunPoint(mesh, bp, tp, ax, az, 900.0f + Rand() % 400, 350.0f, mv.goal))
            {
                StartPlan(i, bot, PLAN_FLEE, now + 3000 + Rand() % 2000);
                return true;
            }
        }
    }
    if (hp <= GUARD_HP_SHARE && gun && !sniping && len < 450.0f && HoldsMelee(f[t].actor) && Due(now, mv.retreatRollAt))
    {
        mv.retreatRollAt = now + 1800 + Rand() % 800;
        if (Chance(0.5f * shy) && RunPoint(mesh, bp, tp, ax, az, 450.0f + Rand() % 250, 200.0f, mv.goal))
        {
            StartPlan(i, bot, PLAN_RETREAT, now + 900 + Rand() % 600);
            return true;
        }
    }
    if (gun && Sniping(wi) && len > MELEE_SWITCH_RANGE && Due(now, mv.retreatRollAt))
    {
        // Sniper guns want their distance badly; guns for middle or long range only now and then
        float close = wi.flex ? 0.3f : 0.5f;
        if (len < wi.range * close)
        {
            mv.retreatRollAt = now + 2000 + Rand() % 600;
            float p = wi.flex ? 0.3f : wi.snipe ? 0.8f : 0.55f;
            float run = wi.snipe ? 700.0f + Rand() % 400 : 500.0f + Rand() % 300;
            if (Chance(p * shy) && RunPoint(mesh, bp, tp, ax, az, run, 200.0f, mv.goal))
            {
                DWORD span = 1500 + Rand() % 1500;
                StartPlan(i, bot, PLAN_RETREAT, now + span);
                // Gets some shots off before it backs off again
                mv.retreatRollAt = now + span + 2000 + Rand() % 1500;
                return true;
            }
        }
    }
    return false;
}

// Bots get clear of a bomb they threw, and mostly of one they see land close by, friend's or foe's.
// True when it started running off.
static const float BOMB_DANGER = 550.0f;
static bool ReactBombs(int i, void* bot, const Fighter* f, const NavMesh* mesh, DWORD now)
{
    Move& mv = g_move[i];
    const float* bp = f[i].pos;
    uint32_t newest = mv.bombSeen;
    bool started = false;
    for (int k = 0; k < MAX_BOMBS; k++)
    {
        const Bomb& b = g_bombs[k];
        if (!b.serial || b.serial <= mv.bombSeen || now - b.at > BOMB_LIFE_MS) continue;
        if (b.serial > newest) newest = b.serial;
        if (started || mv.plan == PLAN_FLEE || mv.plan == PLAN_BOMB || fabsf(b.pos[1] - bp[1]) > 300.0f) continue;
        float ax = bp[0] - b.pos[0], az = bp[2] - b.pos[2];
        float d = sqrtf(ax * ax + az * az);
        float p = 0.0f;
        if (b.owner == i) p = d < 1100.0f ? 1.0f : 0.0f;
        else if (d < 250.0f) p = 0.75f;
        else if (d < BOMB_DANGER && Visible(bp, b.pos))
        {
            float look[3];
            bool seen = !AimFlat(i, now, look) || (-ax * look[0] - az * look[2]) / d > VIEW_COS;
            if (seen) p = 0.75f;
        }
        if (!Chance(p)) continue;
        if (d < 1.0f)
        {
            float look[3];
            if (AimFlat(i, now, look)) { ax = -look[0]; az = -look[2]; }
            else { ax = 1.0f; az = 0.0f; }
        }
        if (!RunPoint(mesh, bp, b.pos, ax, az, 550.0f + Rand() % 250, 250.0f, mv.goal)) continue;
        StartPlan(i, bot, PLAN_BOMB, now + 1500 + Rand() % 800);
        started = true;
    }
    mv.bombSeen = newest;
    return started;
}

static void WalkTo(int i, void* bot, const Fighter* f, int n, const NavMesh* mesh, const Vec3& goal, float len,
                   bool gun, bool switching, bool passive, DWORD now, bool& ok, bool run = false, bool combat = false, bool chase = false);

// Runs to the spot a flee, retreat, run aside, regroup or cover plan picked; true while it does.
// Reaching cover it crouches there.
static bool RunPlan(int i, void* bot, const Fighter* f, int n, int t, const NavMesh* mesh, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    if (mv.plan == PLAN_NONE) return false;
    if (mv.plan == PLAN_RUSH)
    {
        if (Due(now, mv.planUntil)) mv.plan = PLAN_NONE;
        return false;
    }
    const float* bp = f[i].pos;
    float gx = mv.goal.x - bp[0], gz = mv.goal.z - bp[2];
    float gl = sqrtf(gx * gx + gz * gz);
    const Walked& w = g_walked[i];
    bool there = gl < (mv.plan == PLAN_COVER ? 120.0f : mv.plan == PLAN_REGROUP ? 300.0f : 80.0f) ||
                 (w.set && SameGoal(w.goal, mv.goal) && w.atGoal);
    bool stop = there || Due(now, mv.planUntil) || (w.set && SameGoal(w.goal, mv.goal) && w.unreachable);
    if (!stop && (mv.plan == PLAN_FLEE || mv.plan == PLAN_REGROUP || mv.plan == PLAN_COVER) && t >= 0)
    {
        // Caught by a melee fighter: fights back
        float ex = f[t].pos[0] - bp[0], ez = f[t].pos[2] - bp[2];
        stop = ex * ex + ez * ez < 200.0f * 200.0f && HoldsMelee(f[t].actor);
    }
    if (stop)
    {
        if (there && mv.plan == PLAN_COVER && CoverSafe(i, f, n, ClientRoomRule() == S4_RULE_BATTLE_ROYAL, bp))
        {
            if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
            mv.sit = 1;
            mv.sitAt = now;
        }
        mv.plan = PLAN_NONE;
        return false;
    }
    int hs = HeldSlot(bot);
    bool gun = hs >= 0 && IsGun(g_kit[i].w[hs]);
    WalkTo(i, bot, f, n, mesh, mv.goal, gl, gun, false, true, now, ok, true, t >= 0);
    return true;
}

// Out of a tight spot with full SP while alerted or fighting: dodges the way it would walk sideways
static bool SideDodge(int i, void* bot, const float* side, bool combat, DWORD now, bool& ok)
{
    const Sense& se = g_sense[i];
    bool alerted = se.alertAt && now - se.alertAt < ALERT_MS;
    if ((!combat && !alerted) || !Due(now, g_move[i].dodgeAt)) return false;
    if (g_swing[i].kind != SWING_NONE || g_melee[i].move != MV_NONE) return false;
    float sp = BotSp(i, bot, now), engineSp, top = SP_TOP;
    if (EngineSp(bot, engineSp, top)) sp = engineSp;
    if (sp < top - 1.0f) return false;
    float bp[3];
    if (GetPos(bot, bp) && DropAt(bp, side[0], side[2], DODGE_REACH)) return false;
    // A left dodge moves to the left of where the actor faces
    float face[3] = { side[2], 0.0f, -side[0] };
    FaceDir(bot, face);
    NoteMove(i, bot, "dodge out of a tight spot", now);
    ok = SendInput(bot, INPUT_DODGE_LEFT, face);
    SpendSp(i, bot, DODGE_SP, now);
    g_move[i].dodgeAt = now + 1200 + Rand() % 800;
    return true;
}

// At a wall jump's take-off along its path: starts the jump with the SP for it, otherwise routes without wall jumps
static void NavWallJump(int i, void* bot, const float* bp, BotNavState& nav, const NavSteer& s, DWORD now, bool& ok)
{
    Move& mv = g_move[i];
    int st = ActionId(bot);
    if (mv.wj || g_swing[i].kind != SWING_NONE || (st != STATE_NORMAL && st != STATE_MOVING && st != STATE_FASTRUN))
    {
        nav.walking = false;
        float zero[3] = { 0, 0, 0 };
        ok = SendInput(bot, INPUT_STOP, zero);
        return;
    }
    if (!EnoughSp(i, bot, WALL_JUMP_SP, now))
    {
        nav.wallJumps = false;
        nav.repathDue = true;
        return;
    }
    StartWallJump(i, bot, s.dir, 350 + Rand() % 100, now, ok);
    mv.wjNav = true;
    mv.wjLand[0] = s.land.x; mv.wjLand[1] = s.land.y; mv.wjLand[2] = s.land.z;
    NavWallJumped(nav, now);
    if (g_moveNotes < 200)
    {
        g_moveNotes++;
        BOT_LOG("bot %p wall jump along its path, ledge %.0f up", bot, s.land.y - bp[1]);
    }
}

// Heading into a jump, fall or jump pad the bot faces along its path and leaves fighting until it is over it
struct LeapState { DWORD until; Vec3 goal; bool air; };
static LeapState g_leap[MAX_BOTS];
static const DWORD LEAP_HOLD_MS = 400;
static const DWORD LEAP_AIR_MS  = 900;

static bool Leaping(int i, void* bot, DWORD now)
{
    LeapState& lp = g_leap[i];
    if (!lp.until) return false;
    if (!Due(now, lp.until) || (lp.air && Airborne(ActionId(bot)))) return true;
    lp.until = 0;
    lp.air = false;
    return false;
}

static void LeapStep(int i, void* bot, const NavSteer& s, const Vec3& goal, DWORD now, bool& ok)
{
    LeapState& lp = g_leap[i];
    float d[3] = { s.dir[0], 0.0f, s.dir[2] };
    lp.goal = goal;
    g_aim[i].at = 0;
    FaceDir(bot, d);
    ok = SendInput(bot, INPUT_MOVE, d);
    // A run carries on through the jump, a new one doesn't start on the jump itself
    if (ok && s.leapRun && (!s.jump || ActionId(bot) == STATE_FASTRUN))
        RunInput(i, bot, d, true, s.room < RUN_ROOM ? RUN_ROOM : s.room, false, now, ok);
    if (ok && s.jump && g_swing[i].kind == SWING_NONE)
    {
        ok = SendInput(bot, INPUT_JUMP, d);
        lp.air = true;
        lp.until = now + LEAP_AIR_MS;
    }
    else if (!lp.until || (int)(lp.until - now) < (int)LEAP_HOLD_MS) lp.until = now + LEAP_HOLD_MS;
}

// Walks along the navmesh to a goal and hits or shoots what blocks the way. On a goal of its own
// choosing (passive) the bot doesn't hit or jump at the end of a path that falls short of it.
static void WalkTo(int i, void* bot, const Fighter* f, int n, const NavMesh* mesh, const Vec3& goal, float len,
                   bool gun, bool switching, bool passive, DWORD now, bool& ok, bool run, bool combat, bool chase)
{
    const float* bp = f[i].pos;
    BotNavState& nav = g_botNav[i];
    Gun& g = g_gun[i];
    NavSteer s = NavStep(nav, mesh, { bp[0], bp[1], bp[2] }, goal, now, (int)f[i].key);
    NoteNav(i, bot, bp, nav, s);
    Walked& w = g_walked[i];
    bool forGoal = SameGoal(nav.goalPos, goal);
    float gx = goal.x - bp[0], gz = goal.z - bp[2];
    w.goal = goal;
    w.set = true;
    w.atGoal = s.atGoal && (forGoal || gx * gx + gz * gz < 250.0f * 250.0f);
    w.unreachable = forGoal && (nav.path.empty() || !nav.complete);
    // Goal on a broken destructible (fell bridge): report unreachable, pick another goal
    if (mesh && nav.goalNode >= 0 && mesh->Down(nav.goalNode))
    {
        w.unreachable = true;
        return;
    }
    // In the air off a jump pad: only steers toward the landing
    if (s.flying)
    {
        ok = SendInput(bot, INPUT_MOVE, s.dir);
        nav.walking = true;
        return;
    }
    if (s.wallJump)
    {
        NavWallJump(i, bot, bp, nav, s, now, ok);
        return;
    }
    if (s.leap)
    {
        LeapStep(i, bot, s, goal, now, ok);
        nav.walking = true;
        return;
    }
    if (passive && s.atGoal) { s.attack = false; s.jump = false; }
    int hw = HeldSlot(bot);
    if (hw >= 0 && g_kit[i].w[hw].cls == WC_INSTALL) s.attack = false;
    // Walking up to someone with the vital shock it stays on the ground
    if (chase && hw >= 0 && g_kit[i].style[hw] == MS_VITAL && len < VITAL_LEAVE) s.jump = false;
    Ammo am;
    if (gun && s.attack && HeldAmmo(i, bot, am) && (am.mag == 0 || Reloading(bot))) s.attack = false;
    if (s.attack && Due(now, g_nextAttack[i]))
    {
        float d[3] = { s.dir[0], 0.0f, s.dir[2] };
        DirTo(bp, s.aim, d);
        bool rush = s.breaking && len < BREAK_RUSH_RANGE;
        nav.walking = false;
        if (gun)
        {
            // Shoots what blocks the way
            float hx = s.aim.x - bp[0], hz = s.aim.z - bp[2];
            float hd = sqrtf(hx * hx + hz * hz);
            if (hd < 80.0f) hd = 80.0f;
            float eye[3] = { bp[0], bp[1] + EYE_HEIGHT, bp[2] };
            float want[3] = { bp[0] + d[0] * hd, s.aim.y + 50.0f, bp[2] + d[2] * hd };
            TrackAim(i, eye, want, now, true);
            Swing& sw = g_swing[i];
            sw.kind = SWING_FIRE;
            sw.start = now;
            sw.step = 0;
            sw.target = 0;
            sw.hold = 60;
            sw.cooldown = 400;
            sw.dir[0] = d[0]; sw.dir[1] = 0.0f; sw.dir[2] = d[2];
            StepSwing(bot, sw, now, ok);
        }
        else StartAttack(i, bot, d, rush, s.breaking ? (rush ? BREAK_RUSH_MS : BREAK_MS) : ATTACK_MS, now, ok);
    }
    else if (s.sidestep && SideDodge(i, bot, s.dir, combat, now, ok)) nav.walking = true;
    else
    {
        if (!s.jump) Separate(i, f, n, s.dir);
        if (NavMoved(nav, s.dir, { bp[0], bp[1], bp[2] }, now))
        {
            // Stops turning on the spot, the next step walks it away from there
            StandStill(bot);
            nav.walking = false;
        }
        else
        {
            ok = SendInput(bot, INPUT_MOVE, s.dir);
            nav.walking = true;
            RunInput(i, bot, s.dir, run && !s.jump && !s.atGoal, s.room, combat, now, ok, chase);
        }
    }
    if (ok && s.jump && g_swing[i].kind == SWING_NONE) ok = SendInput(bot, INPUT_JUMP, s.dir);
    if (ok && !switching && g_swing[i].kind == SWING_NONE && WantReload(i, bot, combat ? 0.5f : 1.0f, now))
        PressReload(i, bot, now, ok);
}

// Where enemies were seen lately, for placing sentries where they pass often
static const int MAX_TRAFFIC = 64;
static const DWORD TRAFFIC_MS = 120000;
struct Traffic { float pos[3]; DWORD at; uint32_t key; bool set; };
static Traffic g_traffic[MAX_TRAFFIC];
static int g_trafficNext;
static DWORD g_trafficAt[MAX_BOTS];

static void NoteTraffic(int i, const Fighter* f, int t, DWORD now)
{
    if (!Due(now, g_trafficAt[i])) return;
    g_trafficAt[i] = now + 1000;
    Traffic& e = g_traffic[g_trafficNext];
    g_trafficNext = (g_trafficNext + 1) % MAX_TRAFFIC;
    e.pos[0] = f[t].pos[0]; e.pos[1] = f[t].pos[1]; e.pos[2] = f[t].pos[2];
    e.at = now;
    e.key = f[t].key;
    e.set = true;
}

static bool EnemyTraffic(const Traffic& e, const Fighter* f, int i, bool ffa, DWORD now)
{
    return e.set && now - e.at < TRAFFIC_MS && (ffa || (e.key != 0xFF && e.key != f[i].key));
}

// The spot within reach where most enemies were seen lately, if enough passed by
static bool BusySpot(int i, const Fighter* f, bool ffa, DWORD now, float* spot)
{
    const float* bp = f[i].pos;
    int best = -1, most = 2;
    for (int a = 0; a < MAX_TRAFFIC; a++)
    {
        const Traffic& e = g_traffic[a];
        if (!EnemyTraffic(e, f, i, ffa, now)) continue;
        float ox = e.pos[0] - bp[0], oz = e.pos[2] - bp[2];
        if (ox * ox + oz * oz > 3000.0f * 3000.0f || fabsf(e.pos[1] - bp[1]) > 400.0f) continue;
        int count = 0;
        for (int b = 0; b < MAX_TRAFFIC; b++)
        {
            if (b == a || !EnemyTraffic(g_traffic[b], f, i, ffa, now)) continue;
            float ux = g_traffic[b].pos[0] - e.pos[0], uz = g_traffic[b].pos[2] - e.pos[2];
            if (ux * ux + uz * uz < 500.0f * 500.0f) count++;
        }
        if (count > most) { most = count; best = a; }
    }
    if (best < 0) return false;
    spot[0] = g_traffic[best].pos[0]; spot[1] = g_traffic[best].pos[1]; spot[2] = g_traffic[best].pos[2];
    return true;
}

// Waist high lines out from the bot in twelve directions, set where one meets a wall close by
static const int WALL_RAYS = 12;
static int WallRays(const float* bp, float reach, bool* hit)
{
    const Sight* s = MapSightGet();
    int count = 0;
    for (int k = 0; k < WALL_RAYS; k++)
    {
        float ang = k * (6.2831853f / WALL_RAYS);
        Vec3 a = { bp[0], bp[1] + WAIST_HEIGHT, bp[2] }, b = { bp[0] + cosf(ang) * reach, bp[1] + WAIST_HEIGHT, bp[2] + sinf(ang) * reach };
        hit[k] = s && s->Blocked(a, b);
        if (hit[k]) count++;
    }
    return count;
}

static void RayDir(int k, float* d)
{
    float ang = k * (6.2831853f / WALL_RAYS);
    d[0] = cosf(ang); d[1] = 0.0f; d[2] = sinf(ang);
}

// A wall at the bot's side with open floor ahead; faces away from the wall
static bool ByWall(const float* bp, float* face)
{
    bool hit[WALL_RAYS];
    int count = WallRays(bp, 160.0f, hit);
    if (count < 2 || count > WALL_RAYS / 2) return false;
    float sx = 0.0f, sz = 0.0f;
    for (int k = 0; k < WALL_RAYS; k++)
        if (!hit[k]) { float d[3]; RayDir(k, d); sx += d[0]; sz += d[2]; }
    float l = sqrtf(sx * sx + sz * sz);
    if (l < 0.1f) return false;
    face[0] = sx / l; face[1] = 0.0f; face[2] = sz / l;
    return true;
}

// Walls close on two opposite sides with the way through open, as in a door frame; faces along the way through
static bool InDoorway(const float* bp, float* face)
{
    bool hit[WALL_RAYS];
    WallRays(bp, 200.0f, hit);
    const int half = WALL_RAYS / 2, quarter = WALL_RAYS / 4;
    for (int k = 0; k < half; k++)
    {
        if (!hit[k] || !hit[k + half]) continue;
        int a = (k + quarter) % WALL_RAYS, b = (k + quarter + half) % WALL_RAYS;
        if (hit[a] || hit[b]) continue;
        RayDir(Rand() % 2 ? a : b, face);
        return true;
    }
    return false;
}

// The top of a slope, stairs or a drop within two steps on the navmesh; faces down it
static bool AtLedge(const NavMesh* mesh, const float* bp, float* face)
{
    if (!mesh || !mesh->NodeCount()) return false;
    int node = mesh->Nearest({ bp[0], bp[1], bp[2] });
    if (node < 0) return false;
    const Vec3& np = mesh->Node(node);
    float ox = np.x - bp[0], oz = np.z - bp[2];
    if (ox * ox + oz * oz > 150.0f * 150.0f || fabsf(np.y - bp[1]) > 100.0f) return false;
    int count;
    const NavEdge* e = mesh->EdgesOf(node, count);
    for (int a = 0; a < count; a++)
    {
        int hop[2] = { e[a].to, -1 };
        bool drop = e[a].type == NAV_FALL;
        int count2;
        const NavEdge* e2 = mesh->EdgesOf(e[a].to, count2);
        if (!drop && count2 > 0) hop[1] = e2[Rand() % count2].to;
        for (int h = 0; h < 2; h++)
        {
            if (hop[h] < 0) continue;
            const Vec3& q = mesh->Node(hop[h]);
            if (!drop && q.y > np.y - 70.0f) continue;
            float dx = q.x - bp[0], dz = q.z - bp[2];
            float l = sqrtf(dx * dx + dz * dz);
            if (l < 1.0f || l > 400.0f) continue;
            face[0] = dx / l; face[1] = 0.0f; face[2] = dz / l;
            return true;
        }
    }
    return false;
}


// Out of things to place
static bool SlotSpent(int i, void* bot, int slot)
{
    if (g_gun[i].dry & (1 << slot)) return true;
    Ammo a;
    void* weapon = SlotWeapon(bot, slot);
    if (!weapon || !ReadAmmo(weapon, a)) return false;
    if (a.mag == 0 && a.reserve == 0)
    {
        g_gun[i].dry |= (uint8_t)(1 << slot);
        g_usage[i].dryOut++;
        return true;
    }
    return false;
}

// Fighters up around the bot: enemies within the fight reach, anyone within the crowd reach, and the
// closest enemy at any distance
static const float INSTALL_FIGHT_REACH = 1500.0f;
static const float INSTALL_CROWD_REACH = 1200.0f;
static const float INSTALL_CLOSE = ATTACK_RANGE * 2.0f;
struct Around { int foes, crowd, closest; float closestDist; };

static Around TakeStock(const Fighter* f, int n, int i, bool ffa)
{
    Around r = { 0, 0, -1, 1e9f };
    const float* bp = f[i].pos;
    for (int j = 0; j < n; j++)
    {
        if (j == i || !f[j].actor || !f[j].up) continue;
        float dx = f[j].pos[0] - bp[0], dy = fabsf(f[j].pos[1] - bp[1]), dz = f[j].pos[2] - bp[2];
        float d = sqrtf(dx * dx + dz * dz);
        if (d < INSTALL_CROWD_REACH && dy < 300.0f) r.crowd++;
        if (!IsEnemy(f, i, j, ffa)) continue;
        if (d < INSTALL_FIGHT_REACH && dy < 400.0f) r.foes++;
        if (d + dy < r.closestDist) { r.closestDist = d + dy; r.closest = j; }
    }
    return r;
}

static bool FlatDir(const float* from, const float* to, float* d)
{
    float dx = to[0] - from[0], dz = to[2] - from[2];
    float l = sqrtf(dx * dx + dz * dz);
    if (l < 1.0f) return false;
    d[0] = dx / l; d[1] = 0.0f; d[2] = dz / l;
    return true;
}

// Picks something to place here or a busy spot to walk to; true when it starts. In a busy fight or a
// crowd it drops one where it stands facing the enemy, unless an enemy is close enough to hit it.
static bool PlanPlacing(int i, void* bot, const Fighter* f, int n, int t, bool ffa, const NavMesh* mesh, DWORD now)
{
    Placer& p = g_place[i];
    const float* bp = f[i].pos;
    Around ar = TakeStock(f, n, i, ffa);
    if (ar.closestDist < INSTALL_CLOSE) return false;
    const Sense& sn = g_sense[i];
    bool fight = ar.foes >= 2 || (sn.heat >= BATTLE_HEAT * 0.6f && (t >= 0 || ar.foes > 0));
    bool crowd = ar.crowd >= 4;
    float toward[3] = { 0, 0, 0 };
    bool aimed = (t >= 0 && FlatDir(bp, f[t].pos, toward)) ||
        (ar.closest >= 0 && FlatDir(bp, f[ar.closest].pos, toward)) ||
        (sn.heat > 0.0f && FlatDir(bp, sn.heatPos, toward));
    for (int s = 0; s < 3; s++)
    {
        int kind = g_kit[i].w[s].install;
        if (g_kit[i].w[s].cls != WC_INSTALL || !Due(now, p.next[s]) || SlotSpent(i, bot, s)) continue;
        float face[3] = { 0, 0, 0 };
        const char* why = 0;
        if (aimed && fight && Chance(0.6f)) why = "in a fight";
        else if (aimed && crowd && Chance(0.5f)) why = "in a crowd";
        if (why) { face[0] = toward[0]; face[2] = toward[2]; }
        else if (t >= 0) continue;
        else if (kind == INSTALL_SENTRY)
        {
            float spot[3];
            if (!BusySpot(i, f, ffa, now, spot)) continue;
            p.slot = s;
            p.combat = false;
            p.spot[0] = spot[0]; p.spot[1] = spot[1]; p.spot[2] = spot[2];
            float dx = spot[0] - bp[0], dz = spot[2] - bp[2];
            float l = sqrtf(dx * dx + dz * dz);
            p.face[0] = l > 1.0f ? dx / l : 1.0f; p.face[1] = 0.0f; p.face[2] = l > 1.0f ? dz / l : 0.0f;
            p.step = l < 200.0f ? PLACE_SWITCH : PLACE_GO;
            p.until = now + (p.step == PLACE_GO ? 15000 : 2500);
            BOT_LOG("bot %p heads to place a sentry %.0f away", bot, l);
            return true;
        }
        else if (kind == INSTALL_FORCE)
        {
            if (AtLedge(mesh, bp, face) && Chance(0.35f)) why = "at a ledge";
            else if (InDoorway(bp, face) && Chance(0.25f)) why = "in a doorway";
            else if (ByWall(bp, face) && Chance(0.12f)) why = "by a wall";
        }
        else if (kind == INSTALL_NELL)
        {
            if (InDoorway(bp, face) && Chance(0.25f)) why = "in a doorway";
            else if (AtLedge(mesh, bp, face) && Chance(0.25f)) why = "at a ledge";
        }
        if (!why) continue;
        p.slot = s;
        p.combat = t >= 0 || fight || crowd;
        p.spot[0] = bp[0]; p.spot[1] = bp[1]; p.spot[2] = bp[2];
        p.face[0] = face[0]; p.face[1] = 0.0f; p.face[2] = face[2];
        p.step = PLACE_SWITCH;
        p.until = now + 2500;
        BOT_LOG("bot %p places install kind %d here %s (%d foes, %d around)", bot, kind, why, ar.foes, ar.crowd);
        return true;
    }
    return false;
}

// One press of the trigger with the install out, looking down ahead; later presses look closer in
static void PressInstall(int i, void* bot, Placer& p, const float* bp, DWORD now, bool& ok)
{
    float ahead = p.presses ? 150.0f : 300.0f, lift = p.presses ? 0.0f : 20.0f;
    float eye[3] = { bp[0], bp[1] + EYE_HEIGHT, bp[2] };
    float want[3] = { bp[0] + p.face[0] * ahead, bp[1] + lift, bp[2] + p.face[2] * ahead };
    TrackAim(i, eye, want, now, true);
    Swing& sw = g_swing[i];
    sw.kind = SWING_FIRE;
    sw.start = now;
    sw.step = 0;
    sw.target = 0;
    sw.hold = INSTALL_PRESS_MS;
    sw.cooldown = 300;
    sw.dir[0] = p.face[0]; sw.dir[1] = 0.0f; sw.dir[2] = p.face[2];
    StepSwing(bot, sw, now, ok);
    p.presses++;
    p.at = now;
}

// Works through placing; true while it keeps the bot busy. An enemy in sight calls off a walk to a
// spot, and an enemy close enough to hit it calls off any placing not yet down.
static bool Placing(int i, void* bot, const Fighter* f, int n, int t, bool ffa, const NavMesh* mesh, DWORD now, bool& ok)
{
    Placer& p = g_place[i];
    if (!p.nextAny) p.nextAny = now + 10000 + Rand() % 10000;
    if (p.step == PLACE_NONE)
    {
        if (!Due(now, p.checkAt) || !Due(now, p.nextAny)) return false;
        p.checkAt = now + 700 + Rand() % 300;
        if (!PlanPlacing(i, bot, f, n, t, ffa, mesh, now)) return false;
    }
    if (p.step == PLACE_GO || p.step == PLACE_SWITCH || p.step == PLACE_SET)
    {
        bool off = p.step == PLACE_GO && t >= 0;
        if (!off && t >= 0)
        {
            Around ar = TakeStock(f, n, i, ffa);
            off = ar.closestDist < INSTALL_CLOSE;
        }
        if (off)
        {
            p.next[p.slot] = now + 5000;
            p.step = HeldSlot(bot) == p.slot ? PLACE_AFTER : PLACE_NONE;
            p.at = now;
            p.until = now + 2500;
            if (p.step == PLACE_NONE) return false;
        }
    }
    const float* bp = f[i].pos;
    BotNavState& nav = g_botNav[i];
    float zero[3] = { 0, 0, 0 };
    if (p.step == PLACE_GO)
    {
        float gx = p.spot[0] - bp[0], gz = p.spot[2] - bp[2];
        float gl = sqrtf(gx * gx + gz * gz);
        Vec3 goal = { p.spot[0], p.spot[1], p.spot[2] };
        const Walked& w = g_walked[i];
        if (gl < 200.0f || (w.set && SameGoal(w.goal, goal) && w.atGoal))
        {
            p.step = PLACE_SWITCH;
            p.until = now + 2500;
        }
        else if (Due(now, p.until) || (w.set && SameGoal(w.goal, goal) && w.unreachable))
        {
            p.next[p.slot] = now + 20000;
            p.step = PLACE_NONE;
            return false;
        }
        else
        {
            int hs = HeldSlot(bot);
            WalkTo(i, bot, f, n, mesh, goal, gl, hs >= 0 && IsGun(g_kit[i].w[hs]), false, true, now, ok, gl > 400.0f && PeriodRun(i, true, now));
            return true;
        }
    }
    if (p.step == PLACE_SWITCH)
    {
        if (nav.walking) { ok = SendInput(bot, INPUT_STOP, zero); nav.walking = false; }
        // In a fight it keeps facing the enemy it drops it against
        if (p.combat && t >= 0) FlatDir(bp, f[t].pos, p.face);
        if (ok) FaceDir(bot, p.face);
        if (Due(now, p.until))
        {
            BOT_LOG("bot %p could not switch to its install in slot %d", bot, p.slot);
            p.next[p.slot] = now + 20000;
            p.step = PLACE_NONE;
            return false;
        }
        if (SwitchTo(i, bot, p.slot, now) || !Due(now, g_gun[i].switchAt)) return true;
        if (SlotSpent(i, bot, p.slot)) { p.step = PLACE_AFTER; p.at = now; p.until = now + 2500; return true; }
        Ammo a;
        p.mag = HeldAmmo(i, bot, a) ? a.mag : 0;
        p.presses = 0;
        PressInstall(i, bot, p, bp, now, ok);
        p.step = PLACE_SET;
        p.until = now + INSTALL_BUILD_WAIT_MS;
        return true;
    }
    if (p.step == PLACE_SET)
    {
        // Waits for the install to build itself; pressing again would restart the build
        Ammo a;
        bool held = HeldSlot(bot) == p.slot;
        bool read = held && HeldAmmo(i, bot, a);
        if (!held || (read && a.mag < p.mag))
        {
            if (read) BOT_LOG("bot %p placed install from slot %d, %d left", bot, p.slot, a.mag);
            p.next[p.slot] = now + 25000 + Rand() % 15000;
            p.nextAny = now + 10000 + Rand() % 5000;
            p.step = PLACE_AFTER;
            p.at = now + 300;
            p.until = p.at + 2500;
            return true;
        }
        if (Due(now, p.until))
        {
            BOT_LOG("bot %p could not place its install in slot %d after %d presses", bot, p.slot, p.presses);
            p.next[p.slot] = now + 12000;
            p.nextAny = now + 5000;
            p.step = PLACE_AFTER;
            p.at = now;
            p.until = now + 2500;
            return true;
        }
        if (nav.walking) { ok = SendInput(bot, INPUT_STOP, zero); nav.walking = false; }
        if (ok) FaceDir(bot, p.face);
        return true;
    }
    // Back to a weapon to fight with
    if (!Due(now, p.at)) return true;
    float dist = 800.0f;
    if (t >= 0)
    {
        float dx = f[t].pos[0] - bp[0], dz = f[t].pos[2] - bp[2];
        dist = sqrtf(dx * dx + dz * dz);
    }
    if (SwitchTo(i, bot, PickSlot(i, dist, -1), now) && !Due(now, p.until)) return true;
    p.step = PLACE_NONE;
    return false;
}

// ---- Gun Game ----
// The Gun Game plugin knows each player's tier; its exports are looked up once it is running

typedef int32_t (__cdecl* GgTierFn)(uint64_t id);
typedef int32_t (__cdecl* GgCountFn)();
typedef uint32_t (__cdecl* GgItemFn)();
static GgTierFn g_ggTierOf;
static GgCountFn g_ggCount;
static GgItemFn g_ggVitalItem;
static const uint32_t GG_WIRE_RULE = 11;
static int g_ggTier[MAX_FIGHTERS];
static int g_ggTiers;

static bool GgResolve()
{
    if (g_ggTierOf && g_ggCount && g_ggVitalItem) return true;
    HMODULE m = GetModuleHandleA("GunGame.dll");
    if (!m) return false;
    g_ggTierOf = (GgTierFn)GetProcAddress(m, "GunGame_Tier");
    g_ggCount = (GgCountFn)GetProcAddress(m, "GunGame_TierCount");
    g_ggVitalItem = (GgItemFn)GetProcAddress(m, "GunGame_VitalItem");
    return g_ggTierOf && g_ggCount && g_ggVitalItem;
}

// Whether this is a Gun Game match; reads every fighter's tier (-1 unknown) for the frame
static void GgBegin(const Fighter* f, int n)
{
    g_ggOn = api->ActiveMode() == GG_WIRE_RULE && GgResolve() && g_ggCount() > 1;
    if (!g_ggOn)
    {
        for (int i = 0; i < MAX_BOTS; i++) g_gg[i] = GgBot();
        return;
    }
    g_ggTiers = g_ggCount();
    for (int j = 0; j < n; j++) g_ggTier[j] = -1;
    S4Player all[64];
    int m = api->EnumPlayers(all, 64);
    for (int k = 0; k < m; k++)
        for (int j = 0; j < n; j++)
            if (f[j].actor && f[j].actor == all[k].actor) { g_ggTier[j] = g_ggTierOf(all[k].id); break; }
}

// Tier weapons change under a bot mid-match: rebuilds what it knows of its kit and finds its Vital Shock
static void GgSyncKit(int i, void* bot)
{
    GgBot& g = g_gg[i];
    bool same = true;
    for (int s = 0; s < 3; s++) if (g.item[s] != api->GetWeapon(bot, s)) same = false;
    if (same) return;
    SetupKit(i, bot);
    g_gun[i].dry = 0;
    g_gun[i].pendingSlot = -1;
    g.vital = -1;
    uint32_t vital = g_ggVitalItem();
    for (int s = 0; s < 3; s++)
    {
        g.item[s] = api->GetWeapon(bot, s);
        if (g.item[s] == vital) g.vital = s;
    }
    g.until = 0;
}

static const float GG_VITAL_RANGE = 450.0f;      // close enough to go for a leader
static const float GG_VITAL_END_RANGE = 800.0f;  // and to stop someone close to winning
static const float GG_VITAL_MELEE_RANGE = 200.0f;
static const int GG_END_TIERS = 2;               // this many tiers short of the last count as close to winning

// Odds of a roll going for the Vital Shock: a target above the bot, much more for one near the last tiers,
// and a little against anyone in melee range. Tier 0 has nothing to lose.
static float GgVitalOdds(int own, int theirs, float len)
{
    if (theirs <= 0 || own < 0) return 0.0f;
    int left = g_ggTiers - 1 - theirs;
    float p = 0.0f;
    if (len <= GG_VITAL_RANGE && theirs > own) p = 0.18f + 0.07f * (float)(theirs - own < 5 ? theirs - own : 5);
    if (left <= GG_END_TIERS && len <= GG_VITAL_END_RANGE)
        p = fmaxf(p, left <= 0 ? 0.9f : left == 1 ? 0.75f : 0.55f);
    if (len <= GG_VITAL_MELEE_RANGE) p = fmaxf(p, 0.05f);
    return p;
}

// The Vital Shock slot while the bot goes for a demotion, else -1. Rolls now and then, then holds on to the
// target until the hold runs out, the target is demoted or it gets away.
static int GgVitalSlot(int i, const Fighter* f, int t, float len, DWORD now)
{
    GgBot& g = g_gg[i];
    if (g.vital < 0 || t < 0) { g.until = 0; return -1; }
    int own = g_ggTier[i], theirs = g_ggTier[t];
    if (g.until)
    {
        bool live = f[t].actor == g.target && f[t].up && !Due(now, g.until) && theirs >= g.targetTier &&
                    len <= GG_VITAL_END_RANGE * 1.4f;
        if (live) return g.vital;
        g.until = 0;
        g.rollAt = now + 1500;
        return -1;
    }
    if (!Due(now, g.rollAt)) return -1;
    g.rollAt = now + 1200;
    if (!Chance(GgVitalOdds(own, theirs, len))) return -1;
    g.target = f[t].actor;
    g.targetTier = theirs;
    g.until = now + 2800 + Rand() % 1600;
    if (g_moveNotes < 200)
    {
        g_moveNotes++;
        BOT_LOG("bot %p goes for a demotion: tier %d vs %d, %.0f away", g_bots[i], own + 1, theirs + 1, len);
    }
    return g.vital;
}

// Right after spawning in a free for all or Gun Game room with a crowd close by, a bot mostly runs off
// away from it into the map for a while, ignoring enemies that are not right on it. Worn down, caught up
// close or far enough off it fights as usual again.
static const float SPAWN_CROWD_RANGE = 1400.0f;
static const int   SPAWN_CROWD = 3;
static const float SPAWN_RUN_DONE = 2200.0f;
static const float SPAWN_RUN_CLOSE = 400.0f;

static void SpawnCrowd(int i, void* bot, const Fighter* f, int n, DWORD now)
{
    SpawnRun& r = g_spawnRun[i];
    if (r.actor != bot)
    {
        r = SpawnRun();
        r.actor = bot;
        r.at = now;
    }
    const float* bp = f[i].pos;
    if (!r.rolled)
    {
        if (now - r.at < 600) return;
        r.rolled = true;
        if (g_chaseMe || (!g_ggOn && ClientRoomRule() != S4_RULE_BATTLE_ROYAL)) return;
        int crowd = 0;
        float cx = 0.0f, cz = 0.0f;
        for (int j = 0; j < n; j++)
        {
            if (j == i || !f[j].actor || !f[j].up) continue;
            float dx = f[j].pos[0] - bp[0], dy = fabsf(f[j].pos[1] - bp[1]), dz = f[j].pos[2] - bp[2];
            if (sqrtf(dx * dx + dz * dz) + dy > SPAWN_CROWD_RANGE) continue;
            crowd++;
            cx += f[j].pos[0];
            cz += f[j].pos[2];
        }
        if (crowd < SPAWN_CROWD || !Chance(g_ggOn ? 0.7f : 0.85f)) return;
        float dir[2] = { bp[0] - cx / crowd, bp[2] - cz / crowd };
        BrainEscape(g_brain[i], dir, now);
        memcpy(r.from, bp, 12);
        r.hp = HpFrac(bot);
        r.until = now + 6000 + Rand() % 3000;
        if (g_brainNotes < 150)
        {
            g_brainNotes++;
            BOT_LOG("bot %p escapes a crowded spawn (%d around)", bot, crowd);
        }
        return;
    }
    if (!r.until) return;
    float dx = bp[0] - r.from[0], dz = bp[2] - r.from[2];
    // Worn down from the health it set off with, it grows likelier to turn and fight back from 60% until it nearly always does at 30%
    bool fight = false;
    float left = r.hp > 0.0f ? HpFrac(bot) / r.hp : 1.0f;
    if ((!r.fightRollAt || Due(now, r.fightRollAt)) && left <= 0.6f)
    {
        r.fightRollAt = now + 1500;
        float p = left <= 0.3f ? 0.9f
            : left <= 0.5f ? 0.3f + (0.5f - left) * 3.0f
            : 0.15f + (0.6f - left) * 1.5f;
        fight = Chance(p);
    }
    if (!fight && !Due(now, r.until) && dx * dx + dz * dz < SPAWN_RUN_DONE * SPAWN_RUN_DONE) return;
    r.until = 0;
    if (fight)
    {
        if (g_brainNotes < 150)
        {
            g_brainNotes++;
            BOT_LOG("bot %p stops escaping to fight back at HP %.0f%%", bot, HpFrac(bot) * 100.0f);
        }
        return;
    }
    // Out in the map: forgets the crowd it left behind
    g_target[i] = 0;
    g_sense[i].visible = false;
    g_sense[i].noiseGoal = false;
}

// Outside __try functions: MSVC forbids object unwinding next to SEH
static void ResetBotNav(int i) { g_botNav[i] = BotNavState(); }

// Walks every bot along the navmesh toward its nearest enemy and swings once in range
static void DriveBots(void* local)
{
    DWORD now = GetTickCount();
    const NavMesh* mesh = MapNavGet();
    if (mesh != g_navMesh)
    {
        g_navMesh = mesh;
        g_brainTries = 0;
        g_brainAt = 0;
        g_brainNotes = 0;
        g_senseNotes = 0;
        g_meleeNotes = 0;
        g_moveNotes = 0;
        g_runNotes = 0;
        g_shortRunNotes = 0;
        g_teamNotes = 0;
        memset(g_traffic, 0, sizeof(g_traffic));
        for (int i = 0; i < MAX_BOTS; i++)
        {
            g_botNav[i] = BotNavState();
            g_move[i] = Move();
            g_spawnRun[i].actor = 0;
            BrainReset(g_brain[i], now);
            g_walked[i] = Walked();
        }
    }
    SetupBrainMap(mesh, now);
    MapNavUpdateBlasts(now);
    WatchLocalSp(local, now);

    Fighter f[MAX_FIGHTERS];
    int n = BuildFighters(local, f);
    bool ffa = ClientRoomRule() == S4_RULE_BATTLE_ROYAL;
    GgBegin(f, n);
    g_teamPlay = !ffa && !g_ggOn && !g_chaseMe && ClientRoomRule() != S4_RULE_CHASER;
    if (ClientRoomRule() == S4_RULE_CAPTAIN) WatchCaptains(f, n);
    else g_captainCount = 0;
    if (!g_chaseMe) HearAttacks(f, n, ffa, now);
    NoteFights(f, n, ffa, now);
    NavBeginFrame(3);

    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        if (!bot) continue;
        const float* bp = f[i].pos;
        if (BotDown(i, bot, now)) continue;
        if (FellOut(bp))
        {
            // Fell below the map: note last good spot, drop plan and respawn
            if (!g_fellAt[i] || now - g_fellAt[i] > 3000)
            {
                g_fellAt[i] = now;
                if (g_lastGood[i][0] || g_lastGood[i][1] || g_lastGood[i][2])
                    NavNoteDanger({ g_lastGood[i][0], g_lastGood[i][1], g_lastGood[i][2] }, now);
                if (g_brain[i].mode == BRAIN_POI && g_brain[i].poi >= 0 && g_brain[i].poi < BRAIN_MAX_POIS)
                {
                    g_brain[i].blocked[g_brain[i].poi] = now + 60000;
                    if (!g_brain[i].blocked[g_brain[i].poi]) g_brain[i].blocked[g_brain[i].poi] = 1;
                }
                g_target[i] = 0;
                g_botNav[i] = BotNavState();
                BOT_LOG("bot %p fell below the map at %.0f %.0f %.0f, respawning away from it", bot, bp[0], bp[1], bp[2]);
                EnterState(bot, STATE_DEATH);
            }
            continue;
        }
        memcpy(g_lastGood[i], bp, sizeof(g_lastGood[i]));
        SpawnCrowd(i, bot, f, n, now);
        if (g_ggOn) GgSyncKit(i, bot);
        ReportUsage(i, bot, now);
        BotNavState& nav = g_botNav[i];
        bool ok = true;
        if (nav.flyAt || NavPadAt(mesh, { bp[0], bp[1], bp[2] }) >= 0)
        {
            // On or off a jump pad: rides the launch out before fighting or dodging again
            if (g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
            Vec3 goal = g_leap[i].until ? g_leap[i].goal : nav.goalPos;
            float gx = goal.x - bp[0], gz = goal.z - bp[2];
            int hs = HeldSlot(bot);
            bool gunHeld = hs >= 0 && IsGun(g_kit[i].w[hs]);
            WalkTo(i, bot, f, n, mesh, goal, sqrtf(gx * gx + gz * gz), gunHeld, false, true, now, ok, true, false);
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (!g_chaseMe && Evade(i, bot, f, n, ffa, mesh, now, ok))
        {
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; continue; }
        if (CrowdDodge(i, bot, f, n, now, ok))
        {
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        // Any bot with SP may take wall jumps; paths only include quick ones
        nav.wallJumps = BotSp(i, bot, now) >= WALL_JUMP_SP + 30.0f;
        if (g_swing[i].kind != SWING_NONE)
        {
            Swing& w = g_swing[i];
            bool walked = nav.walking;
            nav.walking = false;
            if (w.kind == SWING_FIRE && w.target)
            {
                // Follows the target while the trigger is held and closes in on one far off,
                // stops early once it is gone, down or out of sight
                int tj = -1;
                for (int j = 0; j < n; j++) if (f[j].actor == w.target) tj = j;
                int hs = HeldSlot(bot);
                bool spin = hs >= 0 && g_kit[i].w[hs].hold;
                bool through = false;
                if (tj >= 0 && hs >= 0 && g_kit[i].w[hs].wall)
                {
                    // Hits through walls while the target stays close
                    float ux = f[tj].pos[0] - bp[0], uz = f[tj].pos[2] - bp[2];
                    through = sqrtf(ux * ux + uz * uz) <= g_kit[i].w[hs].range;
                }
                if (tj >= 0 && f[tj].up && (through || InSight(i, bp, f[tj].pos, w.target, now)))
                {
                    const float* tp = f[tj].pos;
                    float range = hs >= 0 ? g_kit[i].w[hs].range : 0.0f;
                    float tx = tp[0] - bp[0], tz = tp[2] - bp[2];
                    // Emptying a magazine the aim drifts anew now and then
                    if (g_move[i].plan == PLAN_RUSH && now - g_gun[i].errAt > 500)
                    {
                        RollError(g_gun[i], sqrtf(tx * tx + tz * tz), range, true);
                        g_gun[i].errAt = now;
                    }
                    AimAtTarget(i, bp, tp, now);
                    AimFlat(i, now, w.dir);
                    float keep = g_gun[i].keep > 0.0f ? g_gun[i].keep : 0.6f;
                    // A spun up gun keeps firing while the target stays in sight
                    DWORD held = now - w.start;
                    if (spin && held < 8000 && w.hold - held < 300) w.hold += 800;
                    if (range > 0.0f && sqrtf(tx * tx + tz * tz) > range * keep)
                    {
                        NavSteer s = NavStep(nav, mesh, { bp[0], bp[1], bp[2] }, { tp[0], tp[1], tp[2] }, now, (int)f[i].key);
                        if (s.leap && !s.flying)
                        {
                            // A jump or pad lies ahead: lets go of the trigger and takes it facing forward
                            g_leap[i].goal = { tp[0], tp[1], tp[2] };
                            g_leap[i].until = now + LEAP_HOLD_MS;
                            DWORD cap = now - w.start;
                            if (cap < w.hold) w.hold = cap;
                        }
                        if (!s.flying) Separate(i, f, n, s.dir);
                        ok = SendInput(bot, INPUT_MOVE, s.dir);
                        nav.walking = true;
                    }
                    else if (Strafe(i, bot, bp, tp, now, ok)) nav.walking = true;
                }
                else
                {
                    // A spun up gun keeps firing a moment where the target was; a charging one finishes its charge
                    DWORD cap = now - w.start + (spin ? 600 : 0);
                    DWORD full = hs >= 0 && g_kit[i].w[hs].charge && w.hold > 60 ? g_kit[i].w[hs].charge + 100 : 0;
                    if (cap < full) cap = full;
                    if (cap < w.hold) w.hold = cap;
                }
            }
            else if (w.kind == SWING_FIRE && g_aim[i].at && now - g_aim[i].at <= AIM_HOLD_MS) g_aim[i].at = now;
            if (w.kind == SWING_FIRE)
            {
                // Out of rounds: lets go of the trigger
                Ammo am;
                DWORD cap = now - w.start;
                if (HeldAmmo(i, bot, am) && am.mag == 0 && cap < w.hold) w.hold = cap;
            }
            if (ok && walked && !nav.walking)
            {
                float zero[3] = { 0, 0, 0 };
                ok = SendInput(bot, INPUT_STOP, zero);
            }
            bool fire = w.kind == SWING_FIRE;
            if (StepSwing(bot, w, now, ok))
            {
                g_nextAttack[i] = now + w.cooldown;
                if (fire) { g_gun[i].cycles++; g_gun[i].lastShot = now; }
            }
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (g_melee[i].move != MV_NONE)
        {
            Melee& m = g_melee[i];
            bool walked = nav.walking;
            nav.walking = false;
            int tj = -1;
            for (int j = 0; j < n; j++) if (f[j].actor && f[j].actor == m.target) tj = j;
            bool live = tj >= 0 && f[tj].up;
            StepMelee(i, bot, bp, live ? m.target : 0, live ? f[tj].pos : 0, nav.walking, now, ok);
            if (ok && walked && !nav.walking)
            {
                float zero[3] = { 0, 0, 0 };
                ok = SendInput(bot, INPUT_STOP, zero);
            }
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (Leaping(i, bot, now))
        {
            // Over a jump, fall or jump pad: keeps on along the path without fighting
            const LeapState& lp = g_leap[i];
            float gx = lp.goal.x - bp[0], gz = lp.goal.z - bp[2];
            int hs = HeldSlot(bot);
            bool gunHeld = hs >= 0 && IsGun(g_kit[i].w[hs]);
            WalkTo(i, bot, f, n, mesh, lp.goal, sqrtf(gx * gx + gz * gz), gunHeld, false, true, now, ok, true, false);
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (UnstickBot(i, f, n, now)) continue;
        // Repeatedly stuck in one spot: skip to the next waypoint
        if (g_botNav[i].spotEscapes >= 3 && g_botNav[i].spotAt && now - g_botNav[i].spotAt < 5000 &&
            g_botNav[i].next < g_botNav[i].path.size())
        {
            const Vec3& wp = g_botNav[i].path[g_botNav[i].next].pos;
            float dx = wp.x - bp[0], dz = wp.z - bp[2];
            if (dx * dx + dz * dz < 800.0f * 800.0f)
            {
                float q[3] = { wp.x, wp.y, wp.z };
                BOT_LOG("bot %p stuck for too long, moved on to its next waypoint %.0f %.0f %.0f", bot, q[0], q[1], q[2]);
                MoveActor(bot, q);
                ResetBotNav(i);
                continue;
            }
            g_botNav[i].spotEscapes = 0;
        }

        int t = -1;
        if (g_chaseMe)
        {
            t = f[MAX_BOTS].actor && f[MAX_BOTS].up ? MAX_BOTS : -1;
            g_target[i] = t >= 0 ? f[t].actor : 0;
        }
        else t = Perceive(i, f, n, ffa, now);
        // Touchdown: carrier ignores distant fights, grabs a nearby free ball
        if (ClientRoomRule() == S4_RULE_TOUCHDOWN)
        {
            float ballPos[3];
            uint64_t holder = 0;
            bool hasBall = BallState(ballPos, &holder);
            int holderJ = hasBall ? TouchdownHolder(f, n, holder) : -1;
            if (hasBall && TouchdownCarrying(f[i].actor))
            {
                if (t >= 0)
                {
                    float dx = f[t].pos[0] - bp[0], dz = f[t].pos[2] - bp[2];
                    if (dx * dx + dz * dz > 150.0f * 150.0f) t = -1;
                }
            }
            else if (hasBall && holderJ >= 0 && f[holderJ].key != f[i].key)
            {
                // Enemy carrier outranks a nearby fighter
                if (InSight(i, bp, f[holderJ].pos, f[holderJ].actor, now)) t = holderJ;
            }
            else if (hasBall && holder == 0 && t >= 0)
            {
                // Free ball beats distant fights
                float bx = ballPos[0] - bp[0], bz = ballPos[2] - bp[2];
                float ex = f[t].pos[0] - bp[0], ez = f[t].pos[2] - bp[2];
                if (bx * bx + bz * bz < 900.0f * 900.0f && ex * ex + ez * ez > 300.0f * 300.0f) t = -1;
            }
        }
        if (t >= 0 && SpawnEscaping(i, now))
        {
            // Getting away from a crowded spawn: only fights an enemy right on it
            float ex = f[t].pos[0] - bp[0], ez = f[t].pos[2] - bp[2];
            if (ex * ex + ez * ez < SPAWN_RUN_CLOSE * SPAWN_RUN_CLOSE) g_spawnRun[i].until = 0;
            else t = -1;
        }
        bool escaping = SpawnEscaping(i, now);
        if (!g_chaseMe && t >= 0) NoteTraffic(i, f, t, now);
        if (!g_chaseMe && t >= 0 && Due(now, g_sense[i].reactAt) && TryWallJump(i, bot, f, t, now, ok))
        {
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (ok && !g_chaseMe && ReactBombs(i, bot, f, mesh, now) && g_swing[i].kind != SWING_NONE) EndSwing(i, bot);
        if (ok && RunPlan(i, bot, f, n, t, mesh, now, ok))
        {
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (ok && !g_chaseMe && Placing(i, bot, f, n, t, ffa, mesh, now, ok))
        {
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        if (t < 0)
        {
            // Nobody in sight: follows the enemy it lost, goes to see what it heard, else goes where it picks.
            // Long without seeing anyone it stops to look around now and then.
            Sense& s = g_sense[i];
            if (!g_chaseMe && !escaping)
            {
                HearBattle(i, bp, now);
                if (!s.lookNext) s.lookNext = now + 8000 + Rand() % 8000;
                else if (Due(now, s.lookNext))
                {
                    s.lookNext = now + 12000 + Rand() % 14000;
                    if (!s.lookEnd && !s.noiseGoal && !g_target[i] && g_brain[i].mode != BRAIN_HUNT &&
                        now - g_brain[i].contactAt > 10000)
                        StartLook(i, 0, now, 1200 + Rand() % 900);
                }
                if (LookAround(i, bot, now, ok))
                {
                    if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
                    continue;
                }
            }
            Vec3 to;
            bool chase = !g_chaseMe && !escaping && (MemoryGoal(i, bp, now, to) || NoiseGoal(i, bp, now, to));
            bool stay = false, followRun = false;
            // Touchdown objective beats roaming
            bool td = !chase && !escaping && TouchdownGoal(i, f, now, to);
            // Team sightings are worth investigating
            int hs = HeldSlot(bot);
            bool gunHeld = hs >= 0 && IsGun(g_kit[i].w[hs]);
            float keep = !gunHeld ? 0.0f : Sniping(g_kit[i].w[hs]) ? SIGHTING_SNIPE_KEEP : SIGHTING_GUN_KEEP;
            bool share = !chase && !escaping && !td && SharedGoal(i, f, now, ffa, keep, to);
            bool follow = !chase && !escaping && !td && !share && TeamFollow(i, bot, f, n, now, to, stay, followRun);
            bool walk = chase || td || share || (follow && !stay) || (!follow && !td && !share && !g_chaseMe && BrainGoalFor(i, f, n, ffa, mesh, now, to));

            // Answering a call for help it runs all the way
            bool helping = s.noiseGoal && g_teamPlay && !Due(now, g_team[i].helpUntil);
            UseSkill(i, bot, 1e9f, now, ok);
            if (ok && walk)
            {
                float gx = to.x - bp[0], gz = to.z - bp[2];
                float gl = sqrtf(gx * gx + gz * gz);
                // Always run to goals (RunInput still checks room/SP)
                bool run = gl > 250.0f && (follow ? followRun : true);
                WalkTo(i, bot, f, n, mesh, to, gl, gunHeld, false, true, now, ok, run);
            }
            else if (ok)
            {
                // Nowhere to go: stand still, reload a used gun
                float zero[3] = { 0, 0, 0 };
                if (nav.walking) ok = SendInput(bot, INPUT_STOP, zero);
                nav.walking = false;
                if (ok && WantReload(i, bot, 1.0f, now)) PressReload(i, bot, now, ok);
            }
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        const float* tp = f[t].pos;
        if (!Due(now, g_sense[i].reactAt))
        {
            // Just spotted: stops and turns to the enemy before it fights
            float d[3];
            if (nav.walking)
            {
                float zero[3] = { 0, 0, 0 };
                ok = SendInput(bot, INPUT_STOP, zero);
                nav.walking = false;
            }
            if (ok && DirTo(bp, { tp[0], tp[1], tp[2] }, d)) FaceDir(bot, d);
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        Vec3 goal = { tp[0], tp[1], tp[2] };
        float dx = tp[0] - bp[0], dz = tp[2] - bp[2];
        float len = sqrtf(dx * dx + dz * dz);
        Gun& g = g_gun[i];
        int held = HeldSlot(bot);
        UseSkill(i, bot, len, now, ok);
        if (g_move[i].plan == PLAN_RUSH && len > BERSERK_RANGE * 1.6f) g_move[i].plan = PLAN_NONE;
        int rageSlot = g_move[i].plan == PLAN_RUSH ? RageSlot(i, len, held) : -1;
        int vitalSlot = g_ggOn ? GgVitalSlot(i, f, t, len, now) : -1;
        bool switching = ok && SwitchTo(i, bot, vitalSlot >= 0 ? vitalSlot : rageSlot >= 0 ? rageSlot : PickSlot(i, len, held), now);
        WeaponInfo wi = held >= 0 ? g_kit[i].w[held] : WeaponInfo{ WC_NONE, 0.0f, false, false };
        bool gun = !switching && IsGun(wi);
        float reach = wi.cls == WC_MELEE ? wi.range : ATTACK_RANGE;
        if (ok && !g_chaseMe && (TeamMoves(i, bot, f, n, t, len, gun, mesh, now) || PlanMoves(i, bot, f, n, ffa, t, len, wi, gun, mesh, now)) &&
            RunPlan(i, bot, f, n, t, mesh, now, ok))
        {
            if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
            continue;
        }
        bool rush = g_move[i].plan == PLAN_RUSH;
        bool fleeing = TargetAway(i, bp, tp) > 150.0f;

        bool engage = false;
        // A gun that hits through walls needs no clear line up close
        bool through = wi.wall && len <= wi.range;
        if (gun && len <= wi.range * 1.3f && fabsf(tp[1] - bp[1]) < fmaxf(GUN_HEIGHT, len * 0.4f) && (through || InSight(i, bp, tp, f[t].actor, now)))
        {
            // Shots go out a moment after the target comes into view
            if (!g.seenAt) { g.seenAt = now + 300 + Rand() % 300; RollError(g, len, wi.range, g_move[i].plan == PLAN_RUSH); g.keep = KeepShare(wi); }
            engage = true;
        }
        else { g.seenAt = 0; g.lobAt = 0; }

        bool melee = !switching && wi.cls == WC_MELEE;
        bool inReach = !gun && len <= reach && fabsf(tp[1] - bp[1]) <= ATTACK_HEIGHT && InSight(i, bp, tp, f[t].actor, now) &&
                       InOpen(i, f[t].actor);
        if (engage)
        {
            float zero[3] = { 0, 0, 0 };
            AimAtTarget(i, bp, tp, now);
            float keep = g.keep > 0.0f ? g.keep : 0.6f;
            // Careful gunners hold their distance
            if (!rush && keep < 0.8f && HpFrac(bot) <= GUARD_HP_SHARE) keep = 0.8f;
            // Badly hurt in a team room it holds back further
            if (g_teamPlay && !rush && keep < 0.9f && HpFrac(bot) < ESCAPE_HP) keep = 0.9f;
            Ammo am;
            bool known = HeldAmmo(i, bot, am);
            bool reloading = known && Reloading(bot);
            bool empty = known && am.mag == 0;
            // Back on its feet after dodging an attack: fires right away
            Move& mv = g_move[i];
            int own = ActionId(bot);
            if (mv.counterUntil && Due(now, mv.counterAt) && !Due(now, mv.counterUntil) &&
                (own == STATE_NORMAL || own == STATE_MOVING || own == STATE_FASTRUN))
            {
                g_nextAttack[i] = now;
                if (!Due(now, g.seenAt)) g.seenAt = now;
                mv.counterUntil = 0;
            }
            bool dash = len > wi.range || (fleeing && len > wi.range * 0.7f) || (rush && len > wi.range * keep);
            if (dash && BotSp(i, bot, now) < (fleeing ? RUN_START_SP : RUN_WANT_SP)) dash = false;
            // Walks while it loads rather than running
            if (reloading || (empty && am.reserve != 0)) dash = false;
            if (g.lobAt)
            {
                // Keeps going forward through a jump shot
                float d[3] = { len > 1.0f ? dx / len : 0.0f, 0.0f, len > 1.0f ? dz / len : 0.0f };
                dash = false;
                ok = SendInput(bot, INPUT_MOVE, d);
                nav.walking = true;
            }
            else if (len > wi.range * (rush ? 0.25f : keep) || !InOpen(i, f[t].actor))
            {
                // Closes in while shooting, running when far off; jumps and hits at things in the way wait until it stops
                NavSteer s = NavStep(nav, mesh, { bp[0], bp[1], bp[2] }, goal, now, (int)f[i].key);
                NoteNav(i, bot, bp, nav, s);
                if (s.wallJump)
                {
                    dash = false;
                    NavWallJump(i, bot, bp, nav, s, now, ok);
                }
                else if (s.leap && !s.flying)
                {
                    LeapStep(i, bot, s, goal, now, ok);
                    nav.walking = true;
                    if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
                    continue;
                }
                else if (!s.flying && NavMoved(nav, s.dir, { bp[0], bp[1], bp[2] }, now))
                {
                    dash = false;
                    StandStill(bot);
                    nav.walking = false;
                }
                else
                {
                    if (s.flying) dash = false;
                    else Separate(i, f, n, s.dir);
                    ok = SendInput(bot, INPUT_MOVE, s.dir);
                    nav.walking = true;
                    if (dash && ActionId(bot) != STATE_FASTRUN && s.room < RUN_ROOM) dash = false;
                    if (!s.flying) RunInput(i, bot, s.dir, dash && !s.jump, s.room, true, now, ok);
                }
            }
            else if (Strafe(i, bot, bp, tp, now, ok))
            {
                dash = false;
                nav.walking = true;
            }
            else
            {
                dash = false;
                float d[3] = { len > 1.0f ? dx / len : 0.0f, 0.0f, len > 1.0f ? dz / len : 0.0f };
                AimFlat(i, now, d);
                nav.walking = false;
                ok = SendInput(bot, INPUT_STOP, zero);
                if (ok) FaceDir(bot, d);
            }
            if (g.lobAt)
            {
                // The shell leaves near the top of the jump
                if (Due(now, g.lobAt))
                {
                    g.lobAt = 0;
                    if (ok && !reloading && !empty) StartFire(i, bot, wi, f[t].actor, bp, tp, now, ok);
                }
            }
            else if (ok && !dash && !reloading && Due(now, g.reloadAt) && (known ? empty && am.reserve != 0 : g.cycles >= ReloadAfter(wi)))
            {
                PressReload(i, bot, now, ok);
                if (!known) g_nextAttack[i] = now + 1500;
            }
            else if (ok && !dash && !reloading && !empty && Due(now, g.seenAt) && Due(now, g_nextAttack[i]))
            {
                if (wi.lob && len > LOB_JUMP_RANGE && !Airborne(ActionId(bot)) && Chance(LOB_JUMP_CHANCE))
                {
                    // Far off: jumps forward and fires from the air so the shell carries further
                    float d[3] = { len > 1.0f ? dx / len : 0.0f, 0.0f, len > 1.0f ? dz / len : 0.0f };
                    ok = SendInput(bot, INPUT_MOVE, d);
                    if (ok) ok = SendInput(bot, INPUT_JUMP, d);
                    nav.walking = true;
                    g.lobAt = now + 220;
                }
                else StartFire(i, bot, wi, f[t].actor, bp, tp, now, ok);
            }
        }
        else if (melee)
        {
            if (!MeleeFight(i, bot, f, n, t, ffa, held, nav.walking, now, ok) && ok)
                WalkTo(i, bot, f, n, mesh, goal, len, gun, switching, false, now, ok, len > 260.0f, true, true);
        }
        else if (!inReach)
        {
            bool run = len > 300.0f && (!gun || len > wi.range || rush || fleeing || PeriodRun(i, true, now));
            WalkTo(i, bot, f, n, mesh, goal, len, gun, switching, false, now, ok, run, true);
        }
        else
        {
            float d[3] = { len > 1.0f ? dx / len : 0.0f, 0.0f, len > 1.0f ? dz / len : 0.0f };
            float zero[3] = { 0, 0, 0 };
            nav.walking = false;
            ok = SendInput(bot, INPUT_STOP, zero);
            if (ok && !switching && Due(now, g_nextAttack[i])) StartAttack(i, bot, d, false, ATTACK_MS, now, ok);
        }
        if (!ok) { BOT_LOG("input faulted, dropping bot %p", bot); g_bots[i] = 0; }
    }
}

// Half time and the start of a new round: bots leave play as ghosts at their spawn, BotDown respawns them once play resumes
static void HoldBots()
{
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        if (!bot || g_life[i].step == LIFE_HELD) continue;
        EndSwing(i, bot);
        g_botNav[i] = BotNavState();
        // Clear stale tracking from the previous round
        g_target[i] = 0;
        g_sense[i].visible = false;
        g_sense[i].seenAt = 0;
        g_aim[i].at = 0;
        g_walked[i] = Walked();
        PlaceAtSpawn(bot);
        bool ghost = EnterState(bot, STATE_GHOST);
        g_life[i].step = LIFE_HELD;
        BOT_LOG("bot %p held out of play: ghost %d (state %d)", bot, ghost, ActionId(bot));
    }
}

// Match over: bots stop being driven and stand idle until the next match starts
static void ReleaseBots()
{
    for (int i = 0; i < MAX_BOTS; i++)
    {
        if (!g_bots[i]) continue;
        EndSwing(i, g_bots[i]);
        BOT_LOG("bot %p idle", g_bots[i]);
        g_bots[i] = 0;
    }
    for (int i = 0; i < MAX_PENDING; i++) g_pending[i].actor = 0;
}

// Result screen: each client puts its own actor in the result action and sends it to the others.
// That action ranks the actor shortly after and adds the winning team's top five to the result panels.
// Bots have no client, so every player's game puts them in it locally.
static const int OFF_RESULT_RANK = 0x2BC;
static void ResultPose(bool result)
{
    static uint8_t step[MAX_ROSTER];
    if (!result) { memset(step, 0, sizeof(step)); return; }
    for (int i = 0; i < MAX_ROSTER; i++)
    {
        if (!g_roster[i].used || step[i] == 2) continue;
        void* bot = FindActorById(g_roster[i].lo, 0);
        if (!bot) continue;
        if (step[i] == 0)
        {
            // The rank is only given when the action is entered from another one
            int from = ActionId(bot);
            if (from <= 0) EnterState(bot, STATE_NORMAL);
            bool ok = ActionId(bot) == STATE_RESULT || EnterState(bot, STATE_RESULT);
            BOT_LOG("bot %u result pose %d (from %d)", g_roster[i].lo, ok, from);
            step[i] = 1;
            continue;
        }
        uint8_t rank = 0xFF;
        api->ReadMemory((char*)bot + OFF_RESULT_RANK, &rank, 1);
        if (rank == 0xFF) continue;
        BOT_LOG("bot %u result rank %d", g_roster[i].lo, rank);
        step[i] = 2;
    }
}

// ChangeSubstate_Ack: 1 = first half, 2 = half time, 3 = second half
typedef char (__fastcall* SubstateFn)(void* self, void* edx, int a1, int a2, uint32_t* sub);
static SubstateFn OrigSubstate;
static char __fastcall HookSubstate(void* self, void* edx, int a1, int a2, uint32_t* sub)
{
    uint32_t s = 0;
    __try { s = *sub; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    // Second half: sides swapped, clear first-half avoids and stuck counters
    if (s == 3 && g_halftime)
    {
        NavForgetFailures();
        const DWORD now = GetTickCount();
        for (int i = 0; i < MAX_BOTS; i++)
        {
            ResetBotNav(i);
            BrainReset(g_brain[i], now);
            g_walked[i] = Walked();
            g_target[i] = 0;
        }
        BOT_LOG("second half: bot pathing state reset");
    }
    g_halftime = s == 2;
    g_breakIn = g_resultIn = false;
    if (s == 1) memset(g_navNotes, 0, sizeof(g_navNotes));
    BOT_LOG("round substate %u", s);
    return OrigSubstate(self, edx, a1, a2, sub);
}

// EventMessage_Ack: "next round in" / "chaser in" start the round win camera, "reset round" starts the next round.
// "Result in" / "half time in" count down to the break while players can no longer fight.
enum { EVENT_RESET_ROUND = 15, EVENT_NEXT_ROUND_IN = 16, EVENT_RESULT_IN = 17, EVENT_HALF_TIME_IN = 18, EVENT_CHASER_IN = 28 };
static const DWORD ROUND_RESET_GRACE_MS = 1500;
static bool g_roundReset, g_idled;

static void StartNextRound(const char* why)
{
    if (!g_roundBreak) return;
    g_roundBreak = false;
    g_roundReset = true;
    BOT_LOG("next round: %s", why);
}

#pragma pack(push, 1)
struct EventData { uint64_t value; uint32_t unk; uint16_t extra; };
#pragma pack(pop)
typedef char (__fastcall* EventFn)(void* self, void* edx, int a1, int a2, uint8_t* ev, EventData* data, void* str);
static EventFn OrigEvent;
static char __fastcall HookEvent(void* self, void* edx, int a1, int a2, uint8_t* ev, EventData* data, void* str)
{
    uint8_t e = 0;
    uint64_t wait = 0;
    __try { e = *ev; wait = data->value; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (e == EVENT_NEXT_ROUND_IN || e == EVENT_CHASER_IN)
    {
        if (!wait || wait > 60000) wait = 5000;
        g_roundBreak = true;
        g_idled = false;
        g_roundBreakEnd = GetTickCount() + (DWORD)wait + ROUND_RESET_GRACE_MS;
        BOT_LOG("round over (event %u), next round in %u ms", e, (DWORD)wait);
    }
    else if (e == EVENT_RESET_ROUND) StartNextRound("reset round");
    else if ((e == EVENT_HALF_TIME_IN || e == EVENT_RESULT_IN) && !g_breakIn)
    {
        g_breakIn = true;
        g_resultIn = e == EVENT_RESULT_IN;
        g_idled = false;
        BOT_LOG("break countdown (event %u), bots stop fighting", e);
    }
    return OrigEvent(self, edx, a1, a2, ev, data, str);
}

// ChangeSlaughterer_Ack picks the next chaser, which starts the chaser round
typedef char (__fastcall* SlaughtererFn)(void* self, void* edx, int a1, int a2, int a3, int a4);
static SlaughtererFn OrigSlaughterer;
static char __fastcall HookSlaughterer(void* self, void* edx, int a1, int a2, int a3, int a4)
{
    StartNextRound("new chaser");
    return OrigSlaughterer(self, edx, a1, a2, a3, a4);
}

// CaptainLifeRoundSetUp_Ack: the captains of the new round by account id, with their HP
struct CaptainLife { uint32_t lo, hi; float hp; uint32_t pad; };
typedef char (__fastcall* CaptainSetupFn)(void* self, void* edx, int a1, int a2, void* msg);
static CaptainSetupFn OrigCaptainSetup;
static char __fastcall HookCaptainSetup(void* self, void* edx, int a1, int a2, void* msg)
{
    int count = 0;
    __try
    {
        CaptainLife* it = *(CaptainLife**)((char*)msg + 4);
        CaptainLife* end = *(CaptainLife**)((char*)msg + 8);
        for (; it && it < end && count < MAX_CAPTAINS; it++, count++)
        {
            g_captains[count].lo = it->lo;
            g_captains[count].seenUp = false;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { count = 0; }
    g_captainCount = count;
    BOT_LOG("captain round: %d captains", count);
    return OrigCaptainSetup(self, edx, a1, a2, msg);
}

// Round win camera: bots stand still like players do
static void IdleBots()
{
    if (g_idled) return;
    g_idled = true;
    for (int i = 0; i < MAX_BOTS; i++)
        if (g_bots[i]) { EndSwing(i, g_bots[i]); g_botNav[i] = BotNavState(); }
}

// A spot on the navmesh a short walk away on about the same level
static bool RoamGoal(const float* p, Vec3& goal)
{
    const NavMesh* mesh = MapNavGet();
    int start = mesh ? mesh->Nearest({ p[0], p[1], p[2] }) : -1;
    if (start < 0) return false;
    // Wander a few connected steps along the navmesh from where the bot stands
    for (int t = 0; t < 4; t++)
    {
        int node = start, steps = 2 + Rand() % 4;
        for (int s = 0; s < steps; s++)
        {
            int count;
            const NavEdge* e = mesh->EdgesOf(node, count);
            if (count <= 0) break;
            const NavEdge& next = e[Rand() % count];
            if (next.type == NAV_BREAK || next.type == NAV_WALLJUMP) continue;
            node = next.to;
        }
        const Vec3& v = mesh->Node(node);
        float dx = v.x - p[0], dz = v.z - p[2];
        if (node == start || dx * dx + dz * dz < 150.0f * 150.0f) continue;
        goal = v;
        return true;
    }
    return false;
}

// Countdown to half time or the match result: nobody can fight any more, bots walk around
// now and then without attacking, like in the waiting room
static bool g_calmed;
static void CalmBots(void* local)
{
    DWORD now = GetTickCount();
    const NavMesh* mesh = MapNavGet();
    NavBeginFrame(2);
    if (!g_calmed)
    {
        g_calmed = true;
        for (int i = 0; i < MAX_BOTS; i++)
        {
            if (!g_bots[i]) continue;
            EndSwing(i, g_bots[i]);
            g_botNav[i] = BotNavState();
            g_roam[i] = Roam();
            g_roam[i].until = now + 500 + Rand() % 2500;
        }
        BOT_LOG("bots stop fighting and walk around");
    }
    Fighter f[MAX_FIGHTERS];
    int n = BuildFighters(local, f);
    float zero[3] = { 0, 0, 0 };
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        if (!bot || BotDown(i, bot, now) || UnstickBot(i, f, n, now)) continue;
        Roam& r = g_roam[i];
        BotNavState& nav = g_botNav[i];
        const float* p = f[i].pos;
        if (!r.going)
        {
            if (!Due(now, r.until)) continue;
            if (!RoamGoal(p, r.goal)) { r.until = now + 1000; continue; }
            r.going = true;
            r.until = now + 6000;
            nav = BotNavState();
        }
        NavSteer s = NavStep(nav, mesh, { p[0], p[1], p[2] }, r.goal, now, (int)f[i].key);
        NoteNav(i, bot, p, nav, s);
        float dx = r.goal.x - p[0], dz = r.goal.z - p[2];
        if (!s.flying && (s.atGoal || s.attack || dx * dx + dz * dz < 60.0f * 60.0f || Due(now, r.until)))
        {
            r.going = false;
            r.until = now + 1000 + Rand() % 3000;
            nav.walking = false;
            SendInput(bot, INPUT_STOP, zero);
            continue;
        }
        if (!s.jump && !s.flying) Separate(i, f, n, s.dir);
        if (!s.flying && NavMoved(nav, s.dir, { p[0], p[1], p[2] }, now))
        {
            nav.walking = false;
            StandStill(bot);
            continue;
        }
        SendInput(bot, INPUT_MOVE, s.dir);
        nav.walking = true;
        if (s.jump) SendInput(bot, INPUT_JUMP, s.dir);
    }
}




// Times the local player from going down to respawning. Downs that span half time,
// a round break or an elimination round are not counted.
static void TimeLocalRespawn(void* local)
{
    static bool down, skip, timed;
    static DWORD downAt;
    if (!local) { down = false; timed = false; return; }
    DWORD now = GetTickCount();
    int st = ActionId(local);
    if (st < 0) return;
    if (st == STATE_DEATH || st == STATE_GHOST || st == STATE_DESTRUCTION)
    {
        if (!down) { down = true; skip = false; downAt = now; }
        if (OutOfPlay() || ClientRoomRule() == S4_RULE_CHASER) skip = true;
        return;
    }
    if (!down) return;
    down = false;
    DWORD took = now - downAt;
    if (skip || OutOfPlay() || took < 1000 || took > 30000) return;
    // A player may wait before respawning, so the shortest time of the match counts
    if (!timed || took < g_respawnMs) g_respawnMs = took;
    timed = true;
    BOT_LOG("local player respawned after %u ms, bot respawn delay %u ms", took, g_respawnMs);
}



static bool RemoteHuman(void* actor)
{
    if (!actor || actor == g_local || IsOwnedActor(actor)) return false;
    uint32_t lo = 0;
    api->ReadMemory((char*)actor + OFF_ACTOR_ID_LO, &lo, 4);
    return lo && lo < BOT_ID_BASE;
}

// Hits are worked out on every game. Each player's own game decides the hits it takes from bots and
// the master's game decides every hit a bot takes: a player's hit on a bot is shown on their game right away
// and sent to the master's game, which plays it on its own bot.
typedef void (__fastcall* ApplyDamageFn)(void* actor, void* edx, void* info, uint8_t* applied);
ApplyDamageFn OrigApplyDamage;
DWORD g_localHitAt[MAX_BOTS];


// The game tells allies apart by an actor's "not on the local player's side" flag, comparing the
// attacker's flag with the target's. In free for all rooms everyone but the local player shares 1,
// so bots treat each other as allies. There each owner gets its own non-zero value instead.
typedef uint8_t (__fastcall* SideFlagFn)(void* actor);
static const uintptr_t ADDR_SIDE_FLAG = 0x45B010;
static SideFlagFn OrigSideFlag;
static uint64_t g_sideOwners[254];
static uint32_t g_sideCount;

static uint64_t ReadActorId(void* actor, uint32_t slot)
{
    uint32_t buf[2] = {};
    uint32_t* id = ((uint32_t* (__thiscall*)(void*, uint32_t*))(*(void***)actor)[slot / 4])(actor, buf);
    return id ? ((uint64_t)id[1] << 32) | id[0] : 0;
}

static uint32_t __fastcall HookSideFlag(void* actor)
{
    uint8_t flag = OrigSideFlag(actor);
    if (!flag || ClientRoomRule() != S4_RULE_BATTLE_ROYAL) return flag;
    uint64_t owner = 0;
    __try
    {
        owner = ReadActorId(actor, 0x30);
        if (!(owner >> 48) || !(owner & 0xFFFFFFFFFFFFull)) owner = ReadActorId(actor, 0x2C);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return flag; }
    if (!owner) return flag;
    for (uint32_t i = 0; i < g_sideCount; i++)
        if (g_sideOwners[i] == owner) return i + 2;
    if (g_sideCount == _countof(g_sideOwners)) g_sideCount = 0;
    g_sideOwners[g_sideCount] = owner;
    return ++g_sideCount + 1;
}

static void __fastcall HookApplyDamage(void* actor, void* edx, void* info, uint8_t* applied)
{
    // Notes when a bot's shot lands on someone
    {
        uint32_t from = 0;
        api->ReadMemory((char*)info + 0x10, &from, 4);
        if (from >= BOT_ID_BASE && from != ActorLo(actor))
            for (int b = 0; b < MAX_BOTS; b++)
                if (g_bots[b] && ActorLo(g_bots[b]) == from) { g_gun[b].landedAt = GetTickCount(); break; }
    }
    if (g_puppets || g_syncHost)
    {
        uint32_t from = 0;
        api->ReadMemory((char*)info + 0x10, &from, 4);
        uint32_t me = LocalLo();
        bool owned = IsOwnedActor(actor);
        bool fromBot = from >= BOT_ID_BASE;
        bool drop = (g_puppets && owned && from != me)
                 || (g_syncHost && owned && !fromBot && from && from != me)
                 // Drop bot hits on remote humans too (even if id is unreadable)
                 || (fromBot && actor && actor != g_local && !owned);
        if (drop)
        {
            if (applied) *applied = 0;
            return;
        }
        if (g_puppets && owned)
        {
            int i = BotIndex(actor);
            if (i >= 0) g_localHitAt[i] = GetTickCount();
            SendBotHit(actor, info);
        }
    }
    // A bot hit by someone notices them
    int hurt = BotIndex(actor);
    if (hurt >= 0)
    {
        uint32_t from = 0;
        api->ReadMemory((char*)info + 0x10, &from, 4);
        if (from && from != ActorLo(actor))
        {
            g_sense[hurt].hitLo = from;
            g_sense[hurt].hitAt = GetTickCount();
            g_sense[hurt].checkAt = 0;
            NoteHurt(hurt, actor, from);
        }
    }
    OrigApplyDamage(actor, edx, info, applied);
}

// A shot takes its rounds from the magazine. The game skips this for some actors, so bots spend them
// here as players do; a puppet keeps its last round so it never stalls on a shot its host made.
typedef void (__fastcall* UseAmmoFn)(void* weapon, void* edx, int count);
static const uintptr_t ADDR_USE_AMMO = 0x7FF920;
static UseAmmoFn OrigUseAmmo;

static void* WeaponOwner(void* weapon)
{
    __try
    {
        char* c = *(char**)((char*)weapon + 0x30);
        return c ? *(void**)(c + 4) : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static void __fastcall HookUseAmmo(void* weapon, void* edx, int count)
{
    void* owner = weapon ? WeaponOwner(weapon) : 0;
    if (BotIndex(owner) < 0) { OrigUseAmmo(weapon, edx, count); return; }
    __try
    {
        int mag = AmmoLoaded(weapon, 0);
        if (mag < 0) return;
        int least = g_puppets ? 1 : 0;
        int left = mag - count;
        if (left < least) left = mag < least ? mag : least;
        AmmoSetLoaded(weapon, 0, left);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// The game shows the local player a notice when a mind weapon finds no target, and bots firing theirs
// trip it too. It is only shown while the local player holds a mind weapon.
typedef void (__fastcall* NoTargetNoticeFn)(void* ecx);
static const uintptr_t ADDR_NO_TARGET_NOTICE = 0x7E24C0;
static NoTargetNoticeFn OrigNoTargetNotice;

static void __fastcall HookNoTargetNotice(void* ecx)
{
    bool bots = false;
    for (int k = 0; k < MAX_ROSTER && !bots; k++) bots = g_roster[k].used;
    if (bots)
    {
        void* me = api->LocalActor();
        uint32_t item = 0;
        __try { item = me ? HeldItem(me) : 0; }
        __except (EXCEPTION_EXECUTE_HANDLER) { item = 0; }
        if (item / 1000 != 2060) return;
    }
    OrigNoTargetNotice(ecx);
}

// Lock-on weapons print a no-target line on screen whoever fired them, so it is kept to the local player's
typedef void (__fastcall* NoTargetLineFn)(void* ecx);
static const uintptr_t ADDR_NO_TARGET_LINE = 0x52D1F0;
static NoTargetLineFn OrigNoTargetLine;

static void __fastcall HookNoTargetLine(void* ecx)
{
    void* actor = 0;
    __try { actor = ecx ? *(void**)((char*)ecx + 0x48) : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { actor = 0; }
    if (actor && actor != api->LocalActor()) return;
    OrigNoTargetLine(ecx);
}

// Guns ask where their actor looks before every shot and the game answers from the camera; for bots
// and puppets it answers from where the bot looks instead
typedef char (__fastcall* CamAimFn)(void* ecx, void* edx, void* actor, float range, float* outA, float* outB);
static const uintptr_t ADDR_CAM_AIM = 0x7ED720;
static CamAimFn OrigCamAim;

// Last way each bot actor shot, for shots fired while the bot has no aim of its own
struct ShotDir { void* actor; float d[3]; };
static ShotDir g_shotDir[MAX_ROSTER];
static int g_shotNext;

static void NoteShotDir(void* actor, const float* d)
{
    int slot = -1;
    for (int k = 0; k < MAX_ROSTER && slot < 0; k++) if (g_shotDir[k].actor == actor) slot = k;
    if (slot < 0) { slot = g_shotNext; g_shotNext = (g_shotNext + 1) % MAX_ROSTER; }
    g_shotDir[slot].actor = actor;
    for (int k = 0; k < 3; k++) g_shotDir[slot].d[k] = d[k];
}

static bool LastShotDir(void* actor, float* d)
{
    for (int k = 0; k < MAX_ROSTER; k++)
        if (g_shotDir[k].actor == actor) { for (int j = 0; j < 3; j++) d[j] = g_shotDir[k].d[j]; return true; }
    return false;
}

// Where a bot points its weapon right now: its live aim, its last aim, its walk, then its last shot
static bool BotLookDir(void* actor, DWORD now, float* d, float* reach)
{
    int i = BotIndex(actor);
    if (i >= 0)
    {
        const Aim& a = g_aim[i];
        if (AimDir(i, now, d)) { if (reach) *reach = a.dist + 100.0f; return true; }
        if (a.at)
        {
            float c = cosf(a.pitch);
            d[0] = cosf(a.yaw) * c; d[1] = sinf(a.pitch); d[2] = sinf(a.yaw) * c;
            return true;
        }
        if (a.hasWalk) { for (int k = 0; k < 3; k++) d[k] = a.walk[k]; return true; }
    }
    return LastShotDir(actor, d);
}

static char __fastcall HookCamAim(void* ecx, void* edx, void* actor, float range, float* outA, float* outB)
{
    int i = actor ? BotIndex(actor) : -1;
    float p[3];
    // Bot shots never come from the local camera, even before the bot has aimed or after it left the list
    if ((i < 0 && !(actor && IsOwnedActor(actor))) || !outA || !outB || !GetPos(actor, p))
        return OrigCamAim(ecx, edx, actor, range, outA, outB);
    float eye[3] = { p[0], p[1] + EYE_HEIGHT, p[2] };
    float d[3] = { 0.0f, 0.0f, 1.0f };
    float r = range > 100.0f && range < 100000.0f ? range : 1000.0f;
    char hit = 0;
    __try
    {
        float reach = 0.0f;
        if (BotLookDir(actor, GetTickCount(), d, &reach)) { if (reach > 0.0f) { r = reach; hit = 1; } }
        else BOT_LOG("bot %p shoots with no aim, firing forward", actor);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { d[0] = 0.0f; d[1] = 0.0f; d[2] = 1.0f; hit = 0; }
    NoteShotDir(actor, d);
    for (int k = 0; k < 3; k++) { outA[k] = eye[k]; outB[k] = eye[k] + d[k] * r; }
    return hit;
}

// A new grenade starts on the local camera's line at its shooter's depth and slides forward from the
// camera with collision; shells of other shooters instead start at their own eye and slide along their aim
typedef void (__fastcall* GrenadeStartFn)(void* ecx, void* edx);
static const uintptr_t ADDR_GRENADE_START = 0x8DEC00;
static GrenadeStartFn OrigGrenadeStart;

static void __fastcall HookGrenadeStart(void* ecx, void* edx)
{
    OrigGrenadeStart(ecx, edx);
    static DWORD s_missLog;
    __try
    {
        char* g = (char*)ecx;
        uint32_t lo = *(uint32_t*)(g + 0x10), hi = *(uint32_t*)(g + 0x14);
        void* owner = FindActorById(lo, hi);
        if (!owner)
        {
            void* room = *(void**)0x10E1568;
            if (room) owner = ((void* (__fastcall*)(void*, void*, uint32_t, uint32_t))0x4ADD20)(room, 0, lo, hi);
        }
        if (!owner)
        {
            DWORD now = GetTickCount();
            if (now - s_missLog > 2000) { s_missLog = now; BOT_LOG("grenade %p left on the camera line, shooter %08X%08X not found", ecx, hi, lo); }
            return;
        }
        if (owner == api->LocalActor()) return;
        float p[3], d[3] = { 0.0f, 0.0f, 0.0f };
        bool bot = IsOwnedActor(owner);
        bool aimed = bot ? BotLookDir(owner, GetTickCount(), d, 0) : LastShotDir(owner, d);
        if (!aimed && !bot) return;
        if (!GetPos(owner, p))
        {
            DWORD now = GetTickCount();
            if (now - s_missLog > 2000) { s_missLog = now; BOT_LOG("grenade %p of %p left on the camera line, no shooter position", ecx, owner); }
            return;
        }
        void* body = *(void**)(g + 0x30);
        if (!body) return;
        double lead = *(double*)0xFD8428;
        float s = aimed ? (lead > 0.0 && lead < 500.0 ? (float)lead : 50.0f) : 0.0f;
        float eye[3] = { p[0], p[1] + EYE_HEIGHT, p[2] };
        ((void (__fastcall*)(void*, void*, int, int))0x4E56C0)(body, 0, -1, 0);
        ((void (__fastcall*)(void*, void*, float, float, float))0x4E5790)(body, 0, eye[0], eye[1], eye[2]);
        ((void (__fastcall*)(void*, void*, float, float, float, int))0x4E6A40)(body, 0,
            eye[0] + d[0] * s, eye[1] + d[1] * s, eye[2] + d[2] * s, 0);
        float out[3];
        float* at = ((float* (__fastcall*)(void*, void*, float*))0x4E57D0)(body, 0, out);
        for (int k = 0; k < 3; k++) ((float*)(g + 0x24))[k] = at[k];
        ((void (__fastcall*)(void*, void*, int, int))0x4E56C0)(body, 0, -1, 1);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("could not place grenade %p at its shooter", ecx); }
}









bool HoldsGun(int i, void* bot)
{
    int hs = HeldSlot(bot);
    return hs >= 0 && g_kit[i].w[hs].cls > WC_MELEE;
}



// The game no longer has the bot's actor. Nothing touches the old object again; actors lost
// mid match come back after the respawn delay, idle ones right away.
void LoseActor(int i, DWORD now)
{
    RosterBot& b = g_roster[i];
    void* actor = b.actor;
    bool driven = IsDriven(actor);
    ForgetBot(actor);
    for (int k = 0; k < MAX_PENDING; k++) if (g_pending[k].actor == actor) g_pending[k].actor = 0;
    // Clear all refs to the freed actor, not just g_target (reused-memory hazard)
    for (int k = 0; k < MAX_BOTS; k++)
    {
        if (g_target[k] == actor) g_target[k] = 0;
        if (g_swing[k].target == actor) g_swing[k].target = 0;
        if (g_melee[k].target == actor) g_melee[k].target = 0;
        if (g_move[k].atkActor == actor) g_move[k].atkActor = 0;
        if (g_gun[k].sightOf == actor) g_gun[k].sightOf = 0;
        if (g_team[k].lead == actor) g_team[k].lead = 0;
        if (g_gg[k].target == actor) g_gg[k].target = 0;
    }
    ResetWander(i);
    b.actor = 0;
    b.standbyKey = 0xFF;
    b.tries = 0;
    b.nextTry = driven && !g_puppets ? now + g_respawnMs : now;
    BOT_LOG("bot %u actor %p gone, new actor in %u ms", b.lo, actor, b.nextTry - now);
}


static void S4CALL OnTick(void* local)
{
    DWORD now = GetTickCount();
    ApplyRosterQueue();
    DropLostActors(now);
    g_local = local;
    DrainSync(now);
    UpdateSyncMode(local, now);
    static bool f8;
    bool d8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (d8 && !f8)
    {
        g_chaseMe = !g_chaseMe;
        memset(g_target, 0, sizeof(g_target));
        memset(g_sense, 0, sizeof(g_sense));
        BOT_LOG("every bot chases the local player: %s", g_chaseMe ? "on" : "off");
    }
    f8 = d8;
    TimeLocalRespawn(local);
    int round = api->RoundState();
    // Clear side table on a new match (old owners would make enemies allies)
    static int lastRound = -1;
    if (round == S4_ROUND_PLAYING && lastRound != S4_ROUND_PLAYING)
    {
        g_sideCount = 0;
        memset(g_sideOwners, 0, sizeof(g_sideOwners));
    }
    lastRound = round;
    if (round != S4_ROUND_PLAYING) g_halftime = g_roundBreak = g_roundReset = g_breakIn = g_resultIn = false;
    if (g_roundBreak && Due(GetTickCount(), g_roundBreakEnd)) StartNextRound("wait over");
    if (g_roundReset)
    {
        // New round: every bot leaves play and respawns at its spawn right away
        g_roundReset = false;
        HoldBots();
    }
    if (g_halftime) { HoldBots(); g_calmed = false; }
    else if (g_roundBreak) IdleBots();
    else if (local && g_puppets) { g_calmed = false; DrivePuppets(now); }
    else if (local && (g_breakIn || round == S4_ROUND_RESULT)) CalmBots(local);
    else if (local) { g_calmed = false; DriveBots(local); }
    if (!local && round != S4_ROUND_PLAYING) ReleaseBots();
    ResultPose(round == S4_ROUND_RESULT);
    if (g_syncHost) BroadcastBots(now);
    LogSyncStats(now);
    static DWORD lastDbg;
    if (g_chaseMe && GetTickCount() - lastDbg > 2000)
    {
        lastDbg = GetTickCount();
        for (int i = 0; i < MAX_BOTS; i++)
            if (g_bots[i])
            {
                float bp[3] = {0,0,0};
                GetPos(g_bots[i], bp);
                const BotNavState& ns = g_botNav[i];
                int node = g_navMesh ? g_navMesh->Nearest({ bp[0], bp[1], bp[2] }) : -1;
                BOT_LOG("bot %p pos %.1f %.1f %.1f action %d life %d, floor node y %.1f, path %u waypoint %u type %d, stuck %d still %d swing %d", g_bots[i], bp[0], bp[1], bp[2],
                        ActionId(g_bots[i]), g_life[i].step, node >= 0 ? g_navMesh->Node(node).y : 0.0f, (unsigned)ns.path.size(), (unsigned)ns.next,
                        ns.next < ns.path.size() ? ns.path[ns.next].type : -1, ns.stuckCount, ns.still ? 1 : 0, g_swing[i].kind);
            }
    }

    static bool matchSeen, fromLobby;
    g_inLobby = false;
    if (local || round == S4_ROUND_PLAYING || round == S4_ROUND_RESULT) matchSeen = true;
    if (local)
    {
        // Waiting room actors are taken out and the match gets fresh ones at the map spawns
        if (fromLobby) { fromLobby = false; ResetRosterBots(); }
        UpdateRosterBots(local, false);
        ClearWander();
    }
    else if (round >= 0 && round != S4_ROUND_PLAYING && round != S4_ROUND_RESULT)
    {
        // Room waiting area
        void* standby = api->LocalActor();
        if (standby)
        {
            if (matchSeen) { matchSeen = false; g_calmed = false; ResetRosterBots(); }
            fromLobby = true;
            g_inLobby = true;
            UpdateRosterBots(standby, true);
            LobbyWander();
        }
    }

    now = GetTickCount();
    for (int i = 0; i < MAX_PENDING; i++)
    {
        if (!g_pending[i].actor || (int)(now - g_pending[i].at) < 0) continue;
        void* bot = g_pending[i].actor;
        g_pending[i].actor = 0;
        // The game moves the actor to its roster team once its id is set, so the spawn is picked again here
        RosterBot* rb = RosterOf(bot);
        if (rb && ((g_puppets && HostFresh(*rb, now)) || rb->resume))
        {
            // A puppet appears where the master's bot is, in the same life
            rb->resume = false;
            rb->gen = rb->host.gen;
            MoveActor(bot, rb->host.pos);
        }
        else
        {
            g_avoidSpawn = rb && rb->hasLast ? rb->lastSpawn : 0;
            PlaceAtSpawn(bot);
            g_avoidSpawn = 0;
            if (rb) rb->gen++;
        }
        if (rb && GetPos(bot, rb->lastSpawn)) rb->hasLast = true;
        SetActorName(bot, RosterName(bot));
        EquipLoadout(bot, rb ? KitOf(rb->lo) : 0);
        SetActionById(bot, 5);
        AddBot(bot);
        if (rb) SetRoomState(rb->lo, ROOM_STATE_ALIVE);
        float p[3] = { 0, 0, 0 };
        GetPos(bot, p);
        BOT_LOG("bot %p in play at %.1f %.1f %.1f", bot, p[0], p[1], p[2]);
    }
}

// The server lists every bot's weapons and skill with the match briefing, again whenever bots change
static void ParseLoadouts(const uint8_t* data, uint32_t size, int entry)
{
    if (size < 4) return;
    uint32_t count;
    memcpy(&count, data, 4);
    if (count > MAX_ROSTER || size < 4 + count * entry) { BOT_LOG("bad bot loadout block (%u bytes)", size); return; }
    g_kitCount = 0;
    for (uint32_t k = 0; k < count; k++)
    {
        const uint8_t* e = data + 4 + k * entry;
        BotKit& kit = g_kits[g_kitCount++];
        memcpy(&kit.lo, e, 4);
        memcpy(kit.weapons, e + 8, 12);
        memcpy(&kit.skill, e + 20, 4);
        memcpy(kit.type, e + 24, 3);
        for (int s = 0; s < 3; s++)
            kit.style[s] = entry >= SBL2_ENTRY ? e[28 + s] : StyleOfType(kit.weapons[s], kit.type[s]);
        if (entry >= SBL3_ENTRY) memcpy(kit.costumes, e + 32, sizeof(kit.costumes));
        else memset(kit.costumes, 0, sizeof(kit.costumes));
    }
    BOT_LOG("bot loadouts: %d", g_kitCount);

    // Bots already in play change to their new loadout
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        RosterBot* rb = RosterOf(bot);
        if (!bot || !rb || g_life[i].step != LIFE_ALIVE) continue;
        const BotKit* kit = KitOf(rb->lo);
        if (!kit) continue;
        bool same = true;
        for (int s = 0; s < 3; s++) if (api->GetWeapon(bot, s) != (kit->weapons[s] ? kit->weapons[s] : 0)) same = false;
        if (same) { SetupKit(i, bot); continue; }
        EndSwing(i, bot);
        EquipLoadout(bot, kit);
        SetupKit(i, bot);
        g_gun[i].pendingSlot = -1;
        g_gun[i].cycles = 0;
        g_gun[i].ammoSeen = g_gun[i].ammoSet = g_gun[i].dry = 0;
        BOT_LOG("bot %u loadout %u %u %u skill %u", rb->lo, kit->weapons[0], kit->weapons[1], kit->weapons[2], kit->skill);
    }
}

static void S4CALL OnBotLoadouts(const uint8_t* data, uint32_t size) { ParseLoadouts(data, size, SBL_ENTRY); }
static void S4CALL OnBotLoadouts2(const uint8_t* data, uint32_t size) { ParseLoadouts(data, size, SBL2_ENTRY); }
static void S4CALL OnBotLoadouts3(const uint8_t* data, uint32_t size) { ParseLoadouts(data, size, SBL3_ENTRY); }

S4_PLUGIN_EXPORT int32_t S4CALL S4Plugin_Register(const S4PluginApi* a)
{
    if (!a || a->version < 5 || a->size < offsetof(S4PluginApi, RegisterBriefingBlock)) return 0;
    api = a;
    InitializeCriticalSection(&g_rxLock);
    InitializeCriticalSection(&g_rosterLock);

    if (!RegisterSpawn()) return 0;
    if (!RegisterRoster()) return 0;
    if (!api->HookFunction((void*)0xACB360, (void*)&HookSubstate, (void**)&OrigSubstate)) BOT_LOG("substate hook failed, no half time handling");
    if (!api->HookFunction((void*)0xACAFC0, (void*)&HookEvent, (void**)&OrigEvent)) BOT_LOG("event hook failed, no round break handling");
    if (!api->HookFunction((void*)0xACB550, (void*)&HookSlaughterer, (void**)&OrigSlaughterer)) BOT_LOG("slaughterer hook failed");
    if (!api->HookFunction((void*)0xAD1950, (void*)&HookCaptainSetup, (void**)&OrigCaptainSetup)) BOT_LOG("captain hook failed, captains not prioritized");
    if (!api->RegisterTick(OnTick)) { BOT_LOG("tick registration failed"); return 0; }
    MapNavInit(api->PluginDir(), NavLog);
    if (!api->HookFunction((void*)0x479C80, (void*)&HookLoadStaticScene, (void**)&OrigLoadStaticScene)) BOT_LOG("map load hook failed, no navmesh");
    else if (!api->HookFunction((void*)0xC65020, (void*)&HookLoadScene, (void**)&OrigLoadScene)) BOT_LOG("scene load hook failed, no navmesh");
    else if (!api->HookFunction((void*)0x47A070, (void*)&HookLoadDynamicScene, (void**)&OrigLoadDynamicScene))
    {
        OrigLoadDynamicScene = 0;
        BOT_LOG("dynamic scene hook failed, floors in dynamic scenes are missed");
    }
    // Without the master's id every game keeps running its own bots
    if (!api->HookFunction((void*)ADDR_P2P_EVENT_RECV, (void*)&HookP2PRecv, (void**)&OrigP2PRecv)) BOT_LOG("P2P receive hook failed, no bot sync");
    else if (!api->HookFunction((void*)ADDR_CHANGE_MASTER, (void*)&HookChangeMaster, (void**)&OrigChangeMaster)) BOT_LOG("room master hook failed, no bot sync");
    if (!api->HookFunction((void*)ADDR_APPLY_DAMAGE, (void*)&HookApplyDamage, (void**)&OrigApplyDamage)) BOT_LOG("damage hook failed");
    if (!api->HookFunction((void*)ADDR_CAM_AIM, (void*)&HookCamAim, (void**)&OrigCamAim)) BOT_LOG("camera aim hook failed, bots aim at the crosshair");
    if (!api->HookFunction((void*)ADDR_GRENADE_START, (void*)&HookGrenadeStart, (void**)&OrigGrenadeStart)) BOT_LOG("grenade start hook failed, bot shells start on the camera line");
    if (!api->HookFunction((void*)ADDR_SIDE_FLAG, (void*)&HookSideFlag, (void**)&OrigSideFlag)) BOT_LOG("side flag hook failed, free for all bots cannot hurt each other");
    if (!api->HookFunction((void*)ADDR_USE_AMMO, (void*)&HookUseAmmo, (void**)&OrigUseAmmo)) BOT_LOG("ammo hook failed, bots never run out of rounds");
    if (!api->HookFunction((void*)ADDR_NO_TARGET_NOTICE, (void*)&HookNoTargetNotice, (void**)&OrigNoTargetNotice)) BOT_LOG("notice hook failed");
    if (!api->HookFunction((void*)ADDR_NO_TARGET_LINE, (void*)&HookNoTargetLine, (void**)&OrigNoTargetLine)) BOT_LOG("no-target line hook failed");
    if (api->version < 6 || a->size < sizeof(S4PluginApi) ||
        !(api->RegisterBriefingBlock(SBL3_MAGIC, OnBotLoadouts3) | api->RegisterBriefingBlock(SBL2_MAGIC, OnBotLoadouts2) |
          api->RegisterBriefingBlock(SBL_MAGIC, OnBotLoadouts)))
        BOT_LOG("no bot loadouts from the server, bots use swords");
    BOT_LOG("loaded, room bots spawn automatically, F8 = every bot chases you");
    return 1;
}
