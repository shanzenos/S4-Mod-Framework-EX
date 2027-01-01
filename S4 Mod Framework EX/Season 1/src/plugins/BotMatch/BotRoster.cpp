#include <windows.h>
#include <string.h>
#include "S4PluginAPI.h"
#include "BotShared.h"

PendingBot g_pending[MAX_PENDING];

static bool IsPending(void* actor);
static void QueuePending(void* actor, DWORD at);
// Roster entries (21001) the server sent for bots. The lobby and scoreboard only list a
// player when an actor with the same 64 bit id exists, so each bot actor gets its roster id.
const uint32_t BOT_ID_BASE = 1900000000;
static const uintptr_t ADDR_ROSTER_HANDLER  = 0xACA090;
static const uintptr_t ADDR_ROSTER_TEAM     = 0xBCD500;
// 21001 runs on the network thread; it queues entries for the game thread (ApplyRosterQueue)
struct RosterMsg { uint32_t lo; uint8_t team; char name[32]; };
static const int ROSTER_QUEUE = 64;
static RosterMsg g_rosterQueue[ROSTER_QUEUE];
static int g_rosterHead, g_rosterCount;
CRITICAL_SECTION g_rosterLock;
typedef char (__fastcall* RosterFn)(void* self, void* edx, int a1, int a2, uint32_t* id,
                                    uint8_t* team, uint8_t* mode, uint32_t* exp, void* name);
static RosterFn OrigRoster;

// Copies the nickname out of the packet's game string
static void ReadGameString(const void* src, char* out, size_t cap)
{
    out[0] = 0;
    __try
    {
        const GameString* s = (const GameString*)src;
        if (s->size == 0 || s->size >= cap) return;
        const char* text = s->res >= 16 ? *(const char* const*)s->buf : s->buf;
        memcpy(out, text, s->size);
        out[s->size] = 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}

static char __fastcall HookRoster(void* self, void* edx, int a1, int a2, uint32_t* id,
                                  uint8_t* team, uint8_t* mode, uint32_t* exp, void* name)
{
    char r = OrigRoster(self, edx, a1, a2, id, team, mode, exp, name);
    uint32_t lo = 0, hi = 0;
    uint8_t t = 0;
    __try { lo = id[0]; hi = id[1]; t = *team; } __except (EXCEPTION_EXECUTE_HANDLER) { return r; }
    if (lo >= BOT_ID_BASE && hi == 0)
    {
        char nick[32];
        ReadGameString(name, nick, sizeof(nick));
        BOT_LOG("roster bot id %u team %u name '%s'", lo, t, nick);
        EnterCriticalSection(&g_rosterLock);
        if (g_rosterCount < ROSTER_QUEUE)
        {
            RosterMsg& m = g_rosterQueue[(g_rosterHead + g_rosterCount) % ROSTER_QUEUE];
            m.lo = lo;
            m.team = t;
            strncpy(m.name, nick, sizeof(m.name));
            m.name[sizeof(m.name) - 1] = 0;
            g_rosterCount++;
        }
        LeaveCriticalSection(&g_rosterLock);
    }
    return r;
}
// Game thread: applies the roster entries the network thread queued
void ApplyRosterQueue()
{
    RosterMsg msgs[ROSTER_QUEUE];
    int n = 0;
    EnterCriticalSection(&g_rosterLock);
    while (g_rosterCount > 0 && n < ROSTER_QUEUE)
    {
        msgs[n++] = g_rosterQueue[g_rosterHead];
        g_rosterHead = (g_rosterHead + 1) % ROSTER_QUEUE;
        g_rosterCount--;
    }
    LeaveCriticalSection(&g_rosterLock);

    for (int k = 0; k < n; k++)
    {
        RosterBot* b = 0;
        for (int i = 0; i < MAX_ROSTER && !b; i++)
            if (g_roster[i].used && g_roster[i].lo == msgs[k].lo) b = &g_roster[i];
        for (int i = 0; i < MAX_ROSTER && !b; i++)
            if (!g_roster[i].used)
            {
                b = &g_roster[i];
                b->used = true; b->lo = msgs[k].lo; b->actor = 0; b->nextTry = 0; b->tries = 0; b->standbyKey = 0xFF; b->hasLast = false;
                b->gen = 0; b->resume = false; b->host = HostBot(); b->dressedOn = 0;
            }
        if (!b) continue;
        b->team = msgs[k].team;
        if (msgs[k].name[0]) strcpy(b->name, msgs[k].name);
    }
}
// Nameplate text, the same setter the game uses for remote players
void SetActorName(void* actor, const char* name)
{
    if (!name[0]) return;
    __try { ((void (__fastcall*)(void*, void*, const char*))0x4B8710)(actor, 0, name); }
    __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("could not set name of %p", actor); }
}
void* FindActorById(uint32_t lo, uint32_t hi)
{
    __try
    {
        void* mgr = *(void**)ADDR_ACTOR_MGR_PTR;
        if (!mgr) return 0;
        return ((void* (__fastcall*)(void*, void*, uint32_t, uint32_t))ADDR_FIND_ACTOR_ID)(mgr, 0, lo, hi);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// Team the game's roster holds for a player id, 0 when the player is not in the room
static int RosterTeam(uint32_t lo, uint32_t hi)
{
    __try
    {
        char* state = *(char**)ADDR_ROOM_STATE_PTR;
        char* players = state ? *(char**)(state + 0xB4) : 0;
        void* list = players ? *(void**)(players + 0x10) : 0;
        if (!list) return 0;
        return ((int (__fastcall*)(void*, void*, uint32_t, uint32_t))ADDR_ROSTER_TEAM)(list, 0, lo, hi);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// Room state the game keeps per player (0 alive, 3 spectating, 4 in the waiting room). Every client
// sends its own state to the others, a bot has no client so each player's game sets it locally.
// The result board leaves out players in state 3 or 4.
static const uintptr_t ADDR_SET_ROOM_STATE = 0xBCD620;
void SetRoomState(uint32_t lo, uint8_t state)
{
    __try
    {
        char* st = *(char**)ADDR_ROOM_STATE_PTR;
        char* players = st ? *(char**)(st + 0xB4) : 0;
        void* list = players ? *(void**)(players + 0x10) : 0;
        if (list) ((void (__fastcall*)(void*, void*, uint32_t, uint32_t, uint32_t))ADDR_SET_ROOM_STATE)(list, 0, lo, 0, state);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("could not set room state of bot %u", lo); }
}
// Keeps one actor alive for every bot in the roster. In the waiting area the actors only stand idle,
// once the match runs every actor is placed at its spawn and driven.
void UpdateRosterBots(void* local, bool idle)
{
    static DWORD last;
    DWORD now = GetTickCount();
    if (now - last < 500) return;
    last = now;

    uint32_t localLo = 0, localHi = 0;
    api->ReadMemory((char*)local + OFF_ACTOR_ID_LO, &localLo, 4);
    api->ReadMemory((char*)local + OFF_ACTOR_ID_HI, &localHi, 4);
    if (!RosterTeam(localLo, localHi & 0xFFFF)) return;

    for (int i = 0; i < MAX_ROSTER; i++)
    {
        RosterBot& b = g_roster[i];
        if (!b.used) continue;
        if (!RosterTeam(b.lo, 0)) { ForgetBot(b.actor); b.used = false; continue; }
        void* found = FindActorById(b.lo, 0);
        if (found)
        {
            b.actor = found;
            DressBot(b);
            if (idle)
            {
                // Back from a match or moved to the other team: stand in that team's waiting room
                uint32_t key = TeamKeyOf(found);
                if (key != 0xFF && key != b.standbyKey && PlaceAtStandby(found, key))
                {
                    b.standbyKey = key;
                    b.team = (uint8_t)key;
                    ResetWander(i);
                }
            }
            else b.standbyKey = 0xFF;
            if (!idle && !OutOfPlay() && !IsDriven(found) && !IsPending(found))
            {
                BOT_LOG("bot %u idle actor %p joins the match", b.lo, found);
                QueuePending(found, now);
            }
            continue;
        }
        if (b.actor) LoseActor(i, now);
        if (g_halftime || g_roundBreak || !b.team || b.tries >= 5 || (int)(now - b.nextTry) < 0) continue;
        // Puppets only appear while the master's bot is up
        if (!idle && g_puppets && !HostUp(b, now)) continue;
        b.tries++;
        b.nextTry = now + 1000;

        g_avoidSpawn = !idle && b.hasLast ? b.lastSpawn : 0;
        // The server gives female bots odd ids
        bool female = ((b.lo - BOT_ID_BASE) & 1) != 0;
        void* actor = SpawnBot(local, b.team, idle, female);
        g_avoidSpawn = 0;
        if (!actor) continue;
        bool taken = false;
        for (int j = 0; j < MAX_ROSTER; j++) if (&g_roster[j] != &b && g_roster[j].actor == actor) taken = true;
        if (taken) { BOT_LOG("actor %p already belongs to another bot", actor); continue; }
        b.actor = actor;
        if (idle) b.standbyKey = b.team;
        __try
        {
            *(uint32_t*)((char*)actor + OFF_ACTOR_ID_LO) = b.lo;
            *(uint32_t*)((char*)actor + OFF_ACTOR_ID_HI) = localHi & 0xFFFF0000;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("could not set bot ids"); }
        SetActorName(actor, b.name);
        DressBot(b);
        BOT_LOG("bot %u '%s' actor %p team %u%s", b.lo, b.name, actor, b.team, idle ? " in the waiting room" : "");
    }
}
void ForgetBot(void* actor)
{
    if (!actor) return;
    for (int i = 0; i < MAX_BOTS; i++) if (g_bots[i] == actor) g_bots[i] = 0;
}

bool IsDriven(void* actor)
{
    for (int i = 0; i < MAX_BOTS; i++) if (actor && g_bots[i] == actor) return true;
    return false;
}

static bool IsPending(void* actor)
{
    for (int i = 0; i < MAX_PENDING; i++) if (actor && g_pending[i].actor == actor) return true;
    return false;
}

static void QueuePending(void* actor, DWORD at)
{
    for (int i = 0; i < MAX_PENDING; i++)
        if (!g_pending[i].actor) { g_pending[i].actor = actor; g_pending[i].at = at; return; }
}

const char* RosterName(void* actor)
{
    for (int i = 0; i < MAX_ROSTER; i++) if (g_roster[i].used && g_roster[i].actor == actor) return g_roster[i].name;
    return "";
}

bool IsOwnedActor(void* actor)
{
    for (int i = 0; i < MAX_BOTS; i++) if (g_bots[i] == actor) return true;
    for (int i = 0; i < MAX_ROSTER; i++) if (g_roster[i].used && g_roster[i].actor == actor) return true;
    for (int i = 0; i < MAX_PENDING; i++) if (g_pending[i].actor == actor) return true;
    return false;
}
// Takes the actor out of every team, so the game no longer updates or finds it. The object itself is left alone.
static bool RemoveActor(void* actor)
{
    void* teams[16];
    int n = GetTeams(teams, 16);
    bool removed = false;
    for (int k = 0; k < n; k++)
    {
        __try { removed |= (((uint8_t (__fastcall*)(void*, void*, void*))0x4D7980)(teams[k], 0, actor) & 0xFF) != 0; }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return removed;
}
// Leaving the waiting room or coming back to it: every bot actor is removed and the roster
// spawns a fresh one for where the player now is
void ResetRosterBots()
{
    DWORD now = GetTickCount();
    for (int i = 0; i < MAX_ROSTER; i++)
    {
        RosterBot& b = g_roster[i];
        if (!b.used) continue;
        SetRoomState(b.lo, ROOM_STATE_LOBBY);
        b.resume = false;
        void* actor = b.actor ? b.actor : FindActorById(b.lo, 0);
        if (!actor) continue;
        for (int k = 0; k < MAX_BOTS; k++) if (g_bots[k] == actor) EndSwing(k, actor);
        StandStill(actor);
        ForgetBot(actor);
        for (int k = 0; k < MAX_PENDING; k++) if (g_pending[k].actor == actor) g_pending[k].actor = 0;
        for (int k = 0; k < MAX_BOTS; k++) if (g_target[k] == actor) g_target[k] = 0;
        ResetWander(i);
        b.standbyKey = 0xFF;
        bool removed = RemoveActor(actor);
        if (removed && FindActorById(b.lo, 0) != actor)
        {
            float p[3];
            if (GetPos(actor, p)) { p[1] -= 100000.0f; MoveActor(actor, p); }
            b.actor = 0;
            b.tries = 0;
            b.nextTry = now + 300;
            BOT_LOG("bot %u actor %p removed, a fresh one follows", b.lo, actor);
            continue;
        }
        // Could not take it out: put the weapon away and stand it idle instead
        int cleared = api->ClearWeaponSlot(actor, 0);
        RefreshWeapons(actor);
        SetActionById(actor, 3);
        BOT_LOG("bot %u actor %p could not be removed, reset in place (weapon cleared %d, action %d)", b.lo, actor, cleared, ActionId(actor));
    }
}
// A dead bot's actor is taken out of the game and a fresh one appears at a spawn point,
// avoiding the one the bot used last. False when the actor could not be removed yet.
bool RespawnFresh(int i, void* bot, DWORD now)
{
    RosterBot* b = 0;
    for (int k = 0; k < MAX_ROSTER; k++) if (g_roster[k].used && g_roster[k].actor == bot) b = &g_roster[k];
    if (!b) return false;
    if (!RemoveActor(bot) || FindActorById(b->lo, 0) == bot)
    {
        BOT_LOG("bot %p could not be removed, retrying", bot);
        return false;
    }
    EndSwing(i, bot);
    g_bots[i] = 0;
    for (int k = 0; k < MAX_PENDING; k++) if (g_pending[k].actor == bot) g_pending[k].actor = 0;
    for (int k = 0; k < MAX_BOTS; k++) if (g_target[k] == bot) g_target[k] = 0;
    float p[3];
    if (GetPos(bot, p)) { p[1] -= 100000.0f; MoveActor(bot, p); }
    b->actor = 0;
    b->tries = 0;
    b->nextTry = now;
    return true;
}
// Leaving a room frees every actor in it, so each bot's actor is checked against the game's own
// lookup before anything else reads or drives it
void DropLostActors(DWORD now)
{
    for (int i = 0; i < MAX_ROSTER; i++)
    {
        RosterBot& b = g_roster[i];
        if (b.used && b.actor && FindActorById(b.lo, 0) != b.actor) LoseActor(i, now);
    }
    auto owned = [](void* actor)
    {
        for (int i = 0; i < MAX_ROSTER; i++) if (g_roster[i].used && g_roster[i].actor == actor) return true;
        return false;
    };
    for (int k = 0; k < MAX_BOTS; k++) if (g_bots[k] && !owned(g_bots[k])) g_bots[k] = 0;
    for (int k = 0; k < MAX_PENDING; k++) if (g_pending[k].actor && !owned(g_pending[k].actor)) g_pending[k].actor = 0;
}

// Roster message hook, registered once at plugin load
bool RegisterRoster()
{
    if (!api->HookFunction((void*)ADDR_ROSTER_HANDLER, (void*)&HookRoster, (void**)&OrigRoster)) { BOT_LOG("roster hook failed"); return false; }
    return true;
}
