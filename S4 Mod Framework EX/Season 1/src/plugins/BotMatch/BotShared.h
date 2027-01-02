// Types and state shared between the BotMatch translation units.
#pragma once
#include <windows.h>
#include <stdint.h>
#include "S4PluginAPI.h"
#include "BotNav.h"   // BotNavState, shared by the bot driver and the sync code

static const int MAX_ROSTER = 32;
static const int MAX_BOTS = 16;
static const int MAX_POINTS = 32;
static const int MAX_PENDING = 16;
typedef float Point3[3];

// The game's string layout: proxy, 16 byte buffer, size, reserve
struct GameString { uint32_t proxy; char buf[16]; uint32_t size; uint32_t res; };
struct PendingBot { void* actor; DWORD at; };

// Actor states the game's action code uses
static const int STATE_GHOST       = 1;
static const int STATE_RESPAWN     = 2;
static const int STATE_NORMAL      = 5;
static const int STATE_DEATH       = 28;
static const int STATE_DESTRUCTION = 30;
static const int STATE_AIRBORNE    = 8;
static const int STATE_MOVING      = 6;
static const int STATE_SIT         = 7;
static const int STATE_FASTRUN     = 21;
static const int STATE_RELOAD      = 25;
static const int STATE_RESULT      = 0x1B;
static const DWORD RESPAWN_MS      = 5000;
static const uint8_t ROOM_STATE_ALIVE = 0;
static const uint8_t ROOM_STATE_LOBBY = 4;

// Input ids the actor's key bindings send to SetInput
static const int INPUT_STOP = 0;
static const int INPUT_MOVE = 2;
static const int INPUT_ATTACK1_HOLD = 4;    // left button held, every frame
static const int INPUT_ATTACK1_DOWN = 5;
static const int INPUT_ATTACK1_END  = 6;    // left button released
static const int INPUT_MELEE_WEAK   = 7;    // left button tapped
static const int INPUT_ATTACK1_LONG = 8;    // left button held past 200 ms
static const int INPUT_ATTACK2_HOLD = 9;
static const int INPUT_ATTACK2_DOWN = 10;
static const int INPUT_ATTACK2_END  = 11;
static const int INPUT_ATTACK2_TAP  = 12;   // right button released within 200 ms
static const int INPUT_JUMP = 0xF;
static const int INPUT_SIT        = 0x12;
static const int INPUT_SIT_END    = 0x13;
static const int INPUT_SKILL      = 0x14;
static const int INPUT_DODGE_LEFT  = 0x1B;  // sidesteps relative to where the actor faces
static const int INPUT_DODGE_RIGHT = 0x1C;
static const int INPUT_FASTRUN     = 0x2A;  // W tapped twice
static const int INPUT_FASTRUN_END = 0x2B;
static const int INPUT_SKILL_END  = 0x15;
static const int INPUT_RELOAD     = 0x1E;
static const int INPUT_SLOT1      = 0x20;   // 0x20..0x22 switch to weapon slot 1..3

static const float EYE_HEIGHT = 120.0f;

// Last state the room master's game sent for a bot
struct HostBot { DWORD at; uint8_t gen, flags, slot; int action, life; float pos[3], vel[2], move[2], hp; };

// gen counts the bot's lives on the master's game, so a puppet knows which life it shows
// resume: this game took the bots over, the next actor appears where the old master's bot was
// dressed: the costumes last put on dressedOn
struct RosterBot
{
    bool used; uint32_t lo; void* actor; DWORD nextTry; int tries; uint8_t team; uint32_t standbyKey;
    char name[32]; bool hasLast; float lastSpawn[3]; uint8_t gen; bool resume; HostBot host;
    void* dressedOn; uint32_t dressed[7];
};

// A bot's server kit from the briefing block
struct BotKit { uint32_t lo, weapons[3], skill; uint8_t type[3], style[3]; uint32_t costumes[7]; };

// A bot's life: alive, waiting to respawn, held out of play, or eliminated for the round
enum { LIFE_ALIVE, LIFE_DEAD, LIFE_HELD, LIFE_ELIMINATED };
struct Life { int step; DWORD at; };

// Bots shown for the room master's game: buttons held there until released, walking state,
// and button presses from the master's game played back one per frame
static const int PUPPET_QUEUE = 8;
struct Puppet
{
    bool hold1, hold2, walking;
    float holdDir[3];
    DWORD holdAt, attackUntil, retryAt, slotAt, tickAt, farSince, runAt;
    int slotTries;
    uint8_t qCmd[PUPPET_QUEUE];
    float qDir[PUPPET_QUEUE][3];
    int qHead, qCount;
};

// A bot's melee swing in progress
struct Swing { int kind; DWORD start; int step; DWORD cooldown, hold; void* target; float dir[3]; };

// Gun handling: weapon switches, sight of the target, shots since the last reload, skill timing
// keep is the share of the gun's range the bot closes in to before it stops, rolled per sighting.
// reloadAt spaces reload presses; ammoSeen, ammoSet and dry hold per slot bits for this life: magazine
// logged, magazine filled because it was never set, and out of rounds with none left to load.
// lobAt is when a jump shot leaves the gun.
struct Gun
{
    int pendingSlot;
    DWORD switchAt, seenAt, sightAt, lastShot, skillAt, skillEnd, aimSentAt, reloadAt;
    void* sightOf;
    bool sight, open;
    int cycles;
    float err[3], keep;
    uint8_t ammoSeen, ammoSet, dry;
    DWORD lobAt, errAt;
    // Going for the head this shot, when it started, when damage it dealt last landed, and no new try before headAfter
    bool headTry;
    DWORD headAt, landedAt, headAfter;
};

// Melee swing kinds
enum { SWING_NONE, SWING_HEAVY, SWING_RIGHT, SWING_FIRE };

// Checks for bots out of HP but stuck in the air, or standing on someone
struct Unstick { DWORD checkAt, stackSince, deadSince, deadAt; float lastY; DWORD offUntil, jumpAt; float offDir[3]; int offTries; DWORD crowdSince, crowdAt; };
// Walks between nearby spots while fighting is over
struct Roam { bool going; Vec3 goal; DWORD until; };
// What each bot knows of its enemies: the one it watches, where and when it last saw it, which way it went
// and who hit it last. Also what it heard: the enemy that attacked close by, where to go see a noise or
// a fight, when it may fight an enemy it just spotted, and its looking around.
struct Sense
{
    float pos[3], vel[2], sample[3];
    DWORD seenAt, checkAt, sampleAt, hitAt;
    uint32_t hitLo;
    bool visible;
    float noise[3], heatPos[3], heat;
    DWORD alertAt, noiseAt, reactAt, battleAt;
    uint32_t alertLo;
    bool noiseGoal;
    float lookBase, lookYaw, lookSide;
    DWORD lookAt, lookEnd, lookTick, lookNext;
};
// Teamplay timings, the enemy a teammate called for help against and who the bot follows
struct Team
{
    DWORD helpRollAt, helpUntil, escapeRollAt, rushRollAt, mindRollAt, mindUntil, followRollAt, followUntil, foeUntil;
    uint32_t foeLo;
    void* lead;
};

static const uint8_t HOST_WALKING = 1;

extern const S4PluginApi* api;
extern RosterBot g_roster[MAX_ROSTER];
extern BotKit g_kits[MAX_ROSTER];
extern int g_kitCount;

// Bot driver state that BotMatch.cpp defines and the sync and puppet code use
extern void* g_bots[MAX_BOTS];
extern Life g_life[MAX_BOTS];
extern Puppet g_puppet[MAX_BOTS];
extern Gun g_gun[MAX_BOTS];
extern Swing g_swing[MAX_BOTS];
extern BotNavState g_botNav[MAX_BOTS];
extern DWORD g_nextAttack[MAX_BOTS];
extern Unstick g_unstick[MAX_BOTS];
extern Roam g_roam[MAX_BOTS];
extern Sense g_sense[MAX_BOTS];
extern Team g_team[MAX_BOTS];
extern void* g_target[MAX_BOTS];
extern float g_sentMove[MAX_BOTS][2];
extern DWORD g_sentMoveAt[MAX_BOTS];
extern DWORD g_localHitAt[MAX_BOTS];
extern DWORD g_respawnMs;
extern bool g_puppets;
extern bool g_inLobby;
extern bool g_syncHost;
extern bool g_resultIn;
extern const uint32_t BOT_ID_BASE;
extern void (__fastcall* OrigApplyDamage)(void* actor, void* edx, void* info, uint8_t* applied);
extern CRITICAL_SECTION g_rxLock;
extern CRITICAL_SECTION g_rosterLock;
extern PendingBot g_pending[MAX_PENDING];
extern const uintptr_t ADDR_ACTOR_MGR_PTR;
extern const uintptr_t ADDR_ROOM_STATE_PTR;
extern const uintptr_t ADDR_FIND_ACTOR_ID;
extern const uintptr_t OFF_ACTOR_ID_LO;
extern const uintptr_t OFF_ACTOR_ID_HI;
extern const uintptr_t ADDR_SPAWN_POS;
extern const uintptr_t ADDR_ROUND_POS;
extern const float* g_avoidSpawn;
extern bool g_halftime;
extern bool g_roundBreak;

uint32_t Rand();
bool OutOfPlay();
int GetTeams(void** out, int cap);
int RefreshWeapons(void* actor);
void LoseActor(int i, DWORD now);
void ForgetBot(void* actor);
void ApplyRosterQueue();
void UpdateRosterBots(void* local, bool idle);
void DropLostActors(DWORD now);
void ResetRosterBots();
void SetActorName(void* actor, const char* name);
void* FindActorById(uint32_t lo, uint32_t hi);
void SetRoomState(uint32_t lo, uint8_t state);
const char* RosterName(void* actor);
bool IsOwnedActor(void* actor);
bool RegisterRoster();
bool RegisterSpawn();
int AreaPoints(uintptr_t posFn, uint32_t key, Point3* pos, Point3* rot);
bool FreeSpotNear(const float* p, void* self, float* out);
uint32_t TeamKeyOf(void* actor);
bool PlaceAtSpawn(void* actor);
bool PlaceAtStandby(void* actor, uint32_t key);
void* SpawnBot(void* local, uint32_t key, bool idle, bool female);

// BotMatch.cpp functions the sync and puppet code call
bool GetPos(void* actor, float* out);
int ActionId(void* actor);
int SetActionById(void* actor, int id);
bool EnterState(void* actor, int id);
void MoveActor(void* actor, const float* p);
float ActorHp(void* actor);
bool CanBeHit(void* actor);
bool SendInput(void* actor, int cmd, float* dir);
void FaceDir(void* actor, const float* d);
void StandStill(void* actor);
int HeldSlot(void* actor);
void SelectSlot(void* bot, int slot);
void TrackAim(int i, const float* eye, const float* want, DWORD now, bool snap);
bool AimDir(int i, DWORD now, float* d);
bool Due(DWORD now, DWORD t);
uint32_t ClientRoomRule();
void EndSwing(int i, void* bot);
bool RespawnFresh(int i, void* bot, DWORD now);
bool IsDriven(void* actor);
bool HoldsGun(int i, void* bot);
RosterBot* RosterOf(void* actor);
RosterBot* RosterByLo(uint32_t lo);
int BotIndex(void* actor);

// BotSync.cpp state and functions BotMatch.cpp uses
extern uint32_t g_teleports;
extern char (__fastcall* OrigP2PRecv)(void*, void*, int, void*, char*, void*);
extern char (__fastcall* OrigChangeMaster)(void*, void*, int, int, uint32_t*);
char __fastcall HookP2PRecv(void* self, void* edx, int hostId, void* ctx, char* compressed, void* data);
char __fastcall HookChangeMaster(void* self, void* edx, int a1, int a2, uint32_t* id);
uint32_t LocalLo();
bool HostFresh(const RosterBot& b, DWORD now);
bool HostAlive(const HostBot& h);
bool HostUp(const RosterBot& b, DWORD now);
void NoteInput(void* actor, int cmd, const float* dir);
void SendBotHit(void* bot, void* info);
void DrainSync(DWORD now);
void UpdateSyncMode(void* local, DWORD now);
void BroadcastBots(DWORD now);
void LogSyncStats(DWORD now);
void LobbyWander();
void ResetWander(int i);
void ClearWander();
void DrivePuppets(DWORD now);

const BotKit* KitOf(uint32_t lo);
void DressBot(RosterBot& b);

#define BOT_LOG(...) do { if (api) api->Log("BotMatch", __VA_ARGS__); } while (0)
