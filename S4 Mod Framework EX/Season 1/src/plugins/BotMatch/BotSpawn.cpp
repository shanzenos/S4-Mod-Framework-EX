#include <windows.h>
#include <string.h>
#include <math.h>
#include "S4PluginAPI.h"
#include "MapNav.h"
#include "BotShared.h"

static const uintptr_t ADDR_CREATE_ACTOR    = 0x9F7210;
static const uintptr_t ADDR_FIND_AREA       = 0x4848A0;
static const uintptr_t ADDR_REGISTER_ACTOR  = 0x4D7EC0;
static const uintptr_t ADDR_SPAWN_HELPER_VT = 0xF730FC;
static const char*     AREA_NAME            = "BotMatch_Spawn";
typedef void  (__fastcall* CreateActorFn)(void* helper, void* edx, int team, char male);
typedef void* (__fastcall* FindAreaFn)(void* self, void* edx, const char* name);
typedef void  (__fastcall* RegisterActorFn)(void* self, void* edx, void* actor, int flag);

static CreateActorFn   CreateActor;
static FindAreaFn      OrigFindArea;
static RegisterActorFn OrigRegisterActor;

// Spawn helper the game reads the area name and spawn spread from
struct Helper { void* vtbl; uint8_t pad[0x100]; };

static void* g_vtable[0x40];
static void* g_area = g_vtable;
static float g_spawnPos[3];
static float g_spawnRot[3];
static void*  g_bot;
static bool   g_spawning;
static void* __fastcall AreaNop(void*) { return 0; }
static void* __fastcall AreaPos(void*, void*, float* out) { memcpy(out, g_spawnPos, sizeof(g_spawnPos)); return out; }
static void* __fastcall AreaRot(void*, void*, float* out) { memcpy(out, g_spawnRot, sizeof(g_spawnRot)); return out; }

static void* __fastcall HookFindArea(void* self, void* edx, const char* name)
{
    if (g_spawning && name && strcmp(name, AREA_NAME) == 0) return &g_area;
    return OrigFindArea(self, edx, name);
}

// The actor registered during our CreateActor call is the bot. The game can also re-register
// actors it already has while doing so, those are ours and are skipped.
static void __fastcall HookRegisterActor(void* self, void* edx, void* actor, int flag)
{
    if (g_spawning && !g_bot && !IsOwnedActor(actor)) g_bot = actor;
    OrigRegisterActor(self, edx, actor, flag);
}
// Position lists of the area manager, each entry tagged with a team key. An index past
// the end of a team's list gives its first entry.
static const uintptr_t ADDR_AREA_MGR_PTR = 0x10E1940;
static const uintptr_t ADDR_STANDBY_POS  = 0x482D00;
const uintptr_t ADDR_SPAWN_POS    = 0x4831D0;
const uintptr_t ADDR_ROUND_POS    = 0x4834A0;
int AreaPoints(uintptr_t posFn, uint32_t key, Point3* pos, Point3* rot)
{
    typedef void (__fastcall* PosFn)(void*, void*, int, uint32_t, uint32_t, float*, float*);
    int n = 0;
    __try
    {
        void* mgr = *(void**)ADDR_AREA_MGR_PTR;
        if (!mgr) return 0;
        for (int i = 0; i < MAX_POINTS; i++)
        {
            float p[3] = { 0, 0, 0 }, r[3] = { 0, 0, 1 };
            ((PosFn)posFn)(mgr, 0, i, key, 0, p, r);
            if (p[0] == 0 && p[1] == 0 && p[2] == 0) break;
            if (i > 0 && memcmp(p, pos[0], sizeof(p)) == 0 && memcmp(r, rot[0], sizeof(r)) == 0) break;
            memcpy(pos[n], p, sizeof(p));
            memcpy(rot[n], r, sizeof(r));
            n++;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}
// Points handed out recently count as taken until the actor placed there shows up at it
struct Claim { float pos[3]; DWORD at; void* owner; };
static Claim g_claims[16];
static const float POINT_CLEAR = 120.0f;
// An actor standing on a point outweighs any number of claims on another
static const int CROWD_ACTOR = 100;

static int CrowdAt(const float* p, void* self);

// Where the bot being spawned last appeared, picked only when no other point is free
const float* g_avoidSpawn;

// One claim per actor, a new pick replaces its old one
static void ClaimPoint(const float* p, void* owner)
{
    int slot = 0;
    for (int i = 1; i < 16; i++) if ((int)(g_claims[i].at - g_claims[slot].at) < 0) slot = i;
    for (int i = 0; owner && i < 16; i++) if (g_claims[i].owner == owner) slot = i;
    memcpy(g_claims[slot].pos, p, 12);
    g_claims[slot].at = GetTickCount();
    g_claims[slot].owner = owner;
}

// Hands a claim made before the actor existed over to it
static void OwnClaim(const float* p, void* owner)
{
    for (int i = 0; i < 16; i++)
        if (!g_claims[i].owner && memcmp(g_claims[i].pos, p, 12) == 0) { g_claims[i].owner = owner; return; }
}

// Free floor on the same level around a point, further out the more tries fail
bool FreeSpotNear(const float* p, void* self, float* out)
{
    const NavMesh* mesh = MapNavGet();
    for (int t = 0; mesh && t < 24; t++)
    {
        float a = (Rand() % 6283) / 1000.0f, r = POINT_CLEAR * (1 + t / 4);
        Vec3 q = { p[0] + cosf(a) * r, p[1], p[2] + sinf(a) * r };
        int node = mesh->Nearest(q);
        if (node < 0) continue;
        const Vec3& v = mesh->Node(node);
        float dx = v.x - q.x, dz = v.z - q.z;
        if (fabsf(v.y - p[1]) > 40.0f || dx * dx + dz * dz > 50.0f * 50.0f) continue;
        float np[3] = { v.x, p[1] > v.y ? p[1] : v.y, v.z };
        if (CrowdAt(np, self)) continue;
        memcpy(out, np, 12);
        return true;
    }
    return false;
}

// A random point of the list with nobody standing on it, else the least crowded one moved
// aside onto free floor
static bool PickPoint(uintptr_t posFn, uint32_t key, void* self, float* pos, float* rot)
{
    Point3 pts[MAX_POINTS], rots[MAX_POINTS];
    int n = AreaPoints(posFn, key, pts, rots);
    if (!n) return false;
    int start = (int)(Rand() % (uint32_t)n), best = start, bestCrowd = 0x7FFFFFFF;
    for (int k = 0; k < n; k++)
    {
        int i = (start + k) % n;
        int c = CrowdAt(pts[i], self);
        if (g_avoidSpawn)
        {
            float dx = pts[i][0] - g_avoidSpawn[0], dz = pts[i][2] - g_avoidSpawn[2];
            if (dx * dx + dz * dz < POINT_CLEAR * POINT_CLEAR && fabsf(pts[i][1] - g_avoidSpawn[1]) < 150.0f) c++;
        }
        if (c < bestCrowd) { best = i; bestCrowd = c; }
        if (!c) break;
    }
    memcpy(pos, pts[best], 12);
    memcpy(rot, rots[best], 12);
    float np[3];
    if (bestCrowd && FreeSpotNear(pos, self, np)) memcpy(pos, np, 12);
    else if (bestCrowd >= CROWD_ACTOR) BOT_LOG("every spawn point is taken, placing on an occupied one");
    ClaimPoint(pos, self);
    return true;
}
// Player spawn point for a team key, false when the map has none for it.
// Round based modes use the round spawn areas, the others the in game ones.
static bool SpawnPointFor(uint32_t teamKey, void* self, float* pos, float* rot)
{
    bool rounds = false;
    __try { rounds = ((uint8_t (__fastcall*)(void*))0x45A860)(0) != 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return PickPoint(rounds ? ADDR_ROUND_POS : ADDR_SPAWN_POS, teamKey, self, pos, rot);
}

// Rule the client runs the room as; custom modes are already swapped to their base mode here
static const uintptr_t ADDR_ROOM_MGR_PTR = 0x10F52C8;
uint32_t ClientRoomRule()
{
    __try
    {
        char* mgr = *(char**)ADDR_ROOM_MGR_PTR;
        char* room = mgr ? *(char**)(mgr + 0x24) : 0;
        return room ? (uint32_t)(*(uint8_t*)(room + 0xC) >> 4) : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Spawn key of the actor's team, 0xFF when unknown
uint32_t TeamKeyOf(void* actor)
{
    uint32_t key = 0xFF;
    __try
    {
        void* teamObj = ((void* (__fastcall*)(void*))(*(void***)actor)[0x38 / 4])(actor);
        if (teamObj) key = ((uint8_t (__fastcall*)(void*))0x41D1B0)((char*)teamObj + 8);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return key;
}

// A team's spawn point. Free for all rooms (Battle Royal and modes running as it) may
// use another team's points, since every player there shares them.
static bool FindSpawnKey(uint32_t key, void* self, float* pos, float* rot)
{
    if (key != 0xFF && SpawnPointFor(key, self, pos, rot)) return true;
    uint32_t rule = ClientRoomRule();
    if (rule != S4_RULE_BATTLE_ROYAL) { BOT_LOG("no spawn point for team %u (rule %u)", key, rule); return false; }
    const uint32_t others[4] = { 1, 2, 0, 3 };
    for (uint32_t k : others)
        if (k != key && SpawnPointFor(k, self, pos, rot)) return true;
    return false;
}

static bool FindSpawn(void* actor, float* pos, float* rot)
{
    return FindSpawnKey(TeamKeyOf(actor), actor, pos, rot);
}

// Moves the actor to one of the map's player spawn points, the way the player spawn does
bool PlaceAtSpawn(void* actor)
{
    float pos[3], rot[3];
    if (!FindSpawn(actor, pos, rot)) return false;
    __try
    {
        ((void (__fastcall*)(void*, void*, float, float, float))0x457370)(actor, 0, pos[0], pos[1], pos[2]);
        (*(void (__fastcall***)(void*, void*, float, float, float))actor)[0x88 / 4](actor, 0, rot[0], rot[1], rot[2]);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool FindStandby(uint32_t key, void* self, float* pos, float* rot);
// Creates a bot actor at a spawn point of the given team key. CreateActor takes the team as
// 1 = the local team, 2 = the other one. Idle bots go to the waiting room positions.
void* SpawnBot(void* local, uint32_t key, bool idle, bool female)
{
    float p[3], r[3] = { 0, 0, 1 };
    uint32_t localKey = TeamKeyOf(local);
    int team = key == localKey ? 1 : 2;
    if (idle && FindStandby(key, 0, p, r)) {}
    else if (!FindSpawnKey(key, 0, p, r))
    {
        if (!idle || !GetPos(local, p)) { BOT_LOG("no spawn for bot team key %u (local %u), not spawning", key, localKey); return 0; }
        r[0] = 0; r[1] = 0; r[2] = 1;
    }
    memcpy(g_spawnPos, p, sizeof(p));
    memcpy(g_spawnRot, r, sizeof(r));

    Helper h;
    memset(&h, 0, sizeof(h));
    h.vtbl = (void*)ADDR_SPAWN_HELPER_VT;
    GameString name = {};
    strcpy(name.buf, AREA_NAME);
    name.size = (uint32_t)strlen(AREA_NAME);
    name.res = 15;
    *(GameString**)((char*)&h + 0x10) = &name;

    g_bot = 0;
    g_spawning = true;
    __try { CreateActor(&h, 0, team, female ? 0 : 1); }
    __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("CreateActor faulted"); }
    g_spawning = false;
    if (!g_bot) { BOT_LOG("no bot actor was created for team key %u", key); return 0; }
    OwnClaim(p, g_bot);
    if (idle) return g_bot;
    PlaceAtSpawn(g_bot);
    for (int i = 0; i < MAX_PENDING; i++)
        if (!g_pending[i].actor) { g_pending[i].actor = g_bot; g_pending[i].at = GetTickCount() + 500; break; }
    return g_bot;
}
// A waiting room position of the team that nobody stands on
static bool FindStandby(uint32_t key, void* self, float* pos, float* rot)
{
    if (key == 0xFF) return false;
    return PickPoint(ADDR_STANDBY_POS, key, self, pos, rot);
}
bool PlaceAtStandby(void* actor, uint32_t key)
{
    float pos[3], rot[3];
    if (!FindStandby(key, actor, pos, rot)) return false;
    __try
    {
        ((void (__fastcall*)(void*, void*, float, float, float))0x457370)(actor, 0, pos[0], pos[1], pos[2]);
        (*(void (__fastcall***)(void*, void*, float, float, float))actor)[0x88 / 4](actor, 0, rot[0], rot[1], rot[2]);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    StandStill(actor);
    BOT_LOG("bot %p to waiting room team %u at %.1f %.1f %.1f", actor, key, pos[0], pos[1], pos[2]);
    return true;
}
static bool NearPoint(void* actor, const float* p)
{
    float q[3];
    if (!actor || !GetPos(actor, q)) return false;
    float dx = q[0] - p[0], dz = q[2] - p[2];
    return dx * dx + dz * dz < POINT_CLEAR * POINT_CLEAR && fabsf(q[1] - p[1]) < 150.0f;
}

// Actors and recently handed out points around a position, not counting the asking actor
static int CrowdAt(const float* p, void* self)
{
    int n = 0;
    void* local = api->LocalActor();
    if (local != self && NearPoint(local, p)) n += CROWD_ACTOR;
    for (int i = 0; i < MAX_ROSTER; i++)
        if (g_roster[i].used && g_roster[i].actor != self && NearPoint(g_roster[i].actor, p)) n += CROWD_ACTOR;
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* b = g_bots[i];
        bool roster = false;
        for (int j = 0; j < MAX_ROSTER && !roster; j++) roster = g_roster[j].used && g_roster[j].actor == b;
        if (b && b != self && !roster && NearPoint(b, p)) n += CROWD_ACTOR;
    }
    DWORD now = GetTickCount();
    for (int i = 0; i < 16; i++)
    {
        if (!g_claims[i].at || now - g_claims[i].at > 3000) continue;
        if (self && g_claims[i].owner == self) continue;
        float dx = g_claims[i].pos[0] - p[0], dz = g_claims[i].pos[2] - p[2];
        if (dx * dx + dz * dz < POINT_CLEAR * POINT_CLEAR && fabsf(g_claims[i].pos[1] - p[1]) < 150.0f) n++;
    }
    return n;
}

// Hooks and helper state the spawn code needs, registered once at plugin load
bool RegisterSpawn()
{
    for (int i = 0; i < 0x40; i++) g_vtable[i] = (void*)&AreaNop;
    g_vtable[0x2C / 4] = (void*)&AreaPos;
    g_vtable[0x30 / 4] = (void*)&AreaRot;

    CreateActor = (CreateActorFn)ADDR_CREATE_ACTOR;
    if (!api->HookFunction((void*)ADDR_FIND_AREA, (void*)&HookFindArea, (void**)&OrigFindArea)) { BOT_LOG("FindArea hook failed"); return false; }
    if (!api->HookFunction((void*)ADDR_REGISTER_ACTOR, (void*)&HookRegisterActor, (void**)&OrigRegisterActor)) { BOT_LOG("RegisterActor hook failed"); return false; }
    return true;
}
