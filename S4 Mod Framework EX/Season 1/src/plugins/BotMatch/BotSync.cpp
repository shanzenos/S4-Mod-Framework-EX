// Bot sync, moved out of BotMatch.cpp.
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "BotShared.h"

// Bot sync: the room master's game runs the bots and sends their state over the players' P2P
// event packet, every other game shows its bots as puppets of the master's.
static const uintptr_t ADDR_ROOM_CLIENT     = 0x010E15D0;
static const uintptr_t ADDR_RMI_CONTEXT     = 0xB14040;
static const uintptr_t ADDR_P2P_EVENT_SEND  = 0xAFA6C0;
static const uintptr_t ADDR_ATTACK_INFO_VT  = 0xF113B4;
static const uintptr_t ADDR_ATTACK_INFO_NEW = 0x46F960;
static const uintptr_t ADDR_OPERATOR_NEW    = 0xEFB894;
static const int ATTACK_INFO_SIZE = 0x70;
static const uint8_t SYNC_MAGIC = 0xF0;     // never a first opcode of the game's own event packets
enum { SYNC_STATE = 1, SYNC_EVENT = 2, SYNC_HIT = 4, SYNC_WANDER = 8 };
static const DWORD HOST_STALE_MS = 3000;

#pragma pack(push, 1)
struct SyncHeader { uint8_t magic, type; uint32_t sender; };
struct SyncBot { uint32_t lo; float pos[3]; int16_t vel[2]; int8_t move[2]; int8_t action; uint8_t life, gen, flags; int16_t hp; uint8_t slot; };
struct SyncEvent { SyncHeader h; uint32_t lo; uint8_t gen, cmd; float dir[3]; };
// The attack info's contents after its vtable and reference count
struct SyncHit { SyncHeader h; uint32_t lo; uint8_t gen; uint8_t info[ATTACK_INFO_SIZE - 8]; };
// A waiting room walk, hop or stop and where the bot was when it happened
struct SyncWander { SyncHeader h; uint32_t lo; uint8_t cmd; float dir[3]; float pos[3]; };
#pragma pack(pop)

static volatile uint32_t g_masterLo;   // written by the network thread, read by the game thread
static DWORD g_hostSeenAt;
bool g_syncHost;
static uint32_t g_txStates, g_txEvents, g_txHits, g_rxStates, g_rxEvents, g_rxHits, g_hitsTaken, g_rxDropped;
uint32_t g_teleports;
static uint32_t g_txWander, g_rxWander;
uint32_t LocalLo() { return (uint32_t)api->LocalPlayerId(); }

// Until a master is known every game runs its own bots
static bool IsBotHost() { return g_masterLo == 0 || g_masterLo == LocalLo(); }

bool HostFresh(const RosterBot& b, DWORD now) { return b.host.at && now - b.host.at < HOST_STALE_MS; }
bool HostAlive(const HostBot& h)
{
    return h.life == LIFE_ALIVE && h.action != STATE_DEATH && h.action != STATE_GHOST && h.action != STATE_DESTRUCTION;
}
bool HostUp(const RosterBot& b, DWORD now) { return HostFresh(b, now) && HostAlive(b.host); }

static void SyncHead(SyncHeader& h, uint8_t type) { h.magic = SYNC_MAGIC; h.type = type; h.sender = LocalLo(); }

// Sends to the room's P2P group as an event packet of its own, never compressed
static bool SendSync(const void* buf, int len, bool reliable)
{
    typedef void (__fastcall* ContextFn)(void* self, void* edx, int priority, int reliability, int routed, int encrypt);
    typedef char (__fastcall* SendFn)(void* proxy, void* edx, int hostId, void* ctx, bool* compressed, void* data);
    static uint8_t ctx[2][0x50];
    static bool ready;
    __try
    {
        if (!ready)
        {
            ((ContextFn)ADDR_RMI_CONTEXT)(ctx[0], 0, 2, 1, 0, 0);
            ((ContextFn)ADDR_RMI_CONTEXT)(ctx[1], 0, 3, 0, 0, 0);
            ready = true;
        }
        char* room = (char*)ADDR_ROOM_CLIENT;
        void* proxy = room + 0x30;
        int group = *(int*)(room + 0x58);
        void** vt = *(void***)proxy;
        if (!group || !vt || vt[0x40 / 4] != (void*)ADDR_P2P_EVENT_SEND) return false;
        uint32_t data[5] = { 0, 0, (uint32_t)(uintptr_t)buf, (uint32_t)len, (uint32_t)len };
        bool compressed = false;
        return ((SendFn)ADDR_P2P_EVENT_SEND)(proxy, 0, group, ctx[reliable ? 0 : 1], &compressed, data) != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// On the master's game: movement is sent with the bot's state, button presses right away
void NoteInput(void* actor, int cmd, const float* dir)
{
    int i = BotIndex(actor);
    if (i < 0) return;
    if (cmd == INPUT_MOVE)
    {
        g_sentMove[i][0] = dir ? dir[0] : 0.0f;
        g_sentMove[i][1] = dir ? dir[2] : 0.0f;
        g_sentMoveAt[i] = GetTickCount();
        return;
    }
    if (cmd == INPUT_STOP) { g_sentMoveAt[i] = 0; return; }
    // Fast running is sent with the bot's state
    if (cmd == INPUT_ATTACK2_HOLD || cmd == INPUT_FASTRUN || cmd == INPUT_FASTRUN_END) return;
    // While firing, the aim is sent now and then so the other games shoot where the bot looks
    if (cmd == INPUT_ATTACK1_HOLD)
    {
        if (g_swing[i].kind != SWING_FIRE || GetTickCount() - g_gun[i].aimSentAt < 150) return;
        g_gun[i].aimSentAt = GetTickCount();
    }
    RosterBot* rb = RosterOf(actor);
    if (!rb) return;
    // Attack buttons carry where the bot looks, height included
    float aim[3];
    const float* d = dir;
    if (cmd >= INPUT_ATTACK1_HOLD && cmd <= INPUT_ATTACK2_TAP && AimDir(i, GetTickCount(), aim)) d = aim;
    SyncEvent m;
    SyncHead(m.h, SYNC_EVENT);
    m.lo = rb->lo;
    m.gen = rb->gen;
    m.cmd = (uint8_t)cmd;
    for (int k = 0; k < 3; k++) m.dir[k] = d ? d[k] : 0.0f;
    if (SendSync(&m, sizeof(m), true)) g_txEvents++;
}
// Waiting area: now and then a bot walks a short way or hops around, staying near where it appeared
static const int   WANDER_CHANCE = 60;
static const float WANDER_RADIUS = 500.0f;
struct Wander { void* actor; float home[3]; DWORD next, end, hopAt, settleAt, oddSince; float dir[3]; int hops; bool walk; };
static Wander g_wander[MAX_ROSTER];
void ResetWander(int i) { g_wander[i].actor = 0; }
void ClearWander() { memset(g_wander, 0, sizeof(g_wander)); }

// The master's game picks the waiting room moves and sends each one, the other games play them back
static bool WanderLeader() { return IsBotHost(); }

static void SendWander(int i, int cmd, const float* dir, const float* pos)
{
    if (!g_masterLo || g_masterLo != LocalLo()) return;
    SyncWander m;
    SyncHead(m.h, SYNC_WANDER);
    m.lo = g_roster[i].lo;
    m.cmd = (uint8_t)cmd;
    memcpy(m.dir, dir, sizeof(m.dir));
    memcpy(m.pos, pos, sizeof(m.pos));
    if (SendSync(&m, sizeof(m), true)) g_txWander++;
}

static void OnBotWander(const SyncWander& m)
{
    if (!g_inLobby || WanderLeader()) return;
    RosterBot* rb = RosterByLo(m.lo);
    if (!rb || !rb->actor) return;
    g_rxWander++;
    int i = (int)(rb - g_roster);
    Wander& w = g_wander[i];
    void* bot = rb->actor;
    float p[3];
    if (GetPos(bot, p))
    {
        if (w.actor != bot) { w = Wander(); w.actor = bot; memcpy(w.home, p, sizeof(p)); }
        float dx = m.pos[0] - p[0], dy = m.pos[1] - p[1], dz = m.pos[2] - p[2];
        if (dx * dx + dy * dy + dz * dz > 40.0f * 40.0f) MoveActor(bot, m.pos);
    }
    float dir[3] = { m.dir[0], m.dir[1], m.dir[2] };
    if (m.cmd == INPUT_MOVE)
    {
        memcpy(w.dir, dir, sizeof(dir));
        w.walk = true;
        w.hops = 0;
        // A stop always follows, this only ends a walk whose stop never came
        w.end = GetTickCount() + 5000;
        FaceDir(bot, w.dir);
    }
    else if (m.cmd == INPUT_JUMP) SendInput(bot, INPUT_JUMP, dir);
    else if (m.cmd == INPUT_STOP)
    {
        w.walk = false;
        w.hops = 0;
        SendInput(bot, INPUT_STOP, dir);
    }
}

void LobbyWander()
{
    DWORD now = GetTickCount();
    float zero[3] = { 0, 0, 0 };
    bool leader = WanderLeader();
    for (int i = 0; i < MAX_ROSTER; i++)
    {
        Wander& w = g_wander[i];
        void* bot = g_roster[i].used ? g_roster[i].actor : 0;
        if (!bot) { w.actor = 0; continue; }
        float p[3];
        if (!GetPos(bot, p)) continue;
        if (w.actor != bot)
        {
            w = Wander();
            w.actor = bot;
            memcpy(w.home, p, sizeof(p));
            w.next = now + 2000 + rand() % 4000;
            continue;
        }
        if (w.walk || w.hops)
        {
            if (w.walk) SendInput(bot, INPUT_MOVE, w.dir);
            if (w.hops && Due(now, w.hopAt))
            {
                float d[3] = { 0, 0, 0 };
                if (w.walk) memcpy(d, w.dir, sizeof(d));
                SendInput(bot, INPUT_JUMP, d);
                SendWander(i, INPUT_JUMP, d, p);
                w.hops--;
                w.hopAt = now + 700 + rand() % 400;
            }
            if (Due(now, w.end) && !w.hops)
            {
                w.walk = false;
                SendInput(bot, INPUT_STOP, zero);
                SendWander(i, INPUT_STOP, zero, p);
            }
            continue;
        }
        // A run animation left over after stopping (a landing can pick the move back up) is stopped again.
        // An actor left in any other action, like a landing that never ends, is put back to standing.
        // The airborne action is left to the game.
        if (Due(now, w.settleAt))
        {
            w.settleAt = now + 100;
            int a = ActionId(bot);
            if (a == 6 || a == 10) StandStill(bot);
            if (a == 3 || a == 5 || a == 8) w.oddSince = 0;
            else if (!w.oddSince) w.oddSince = now;
            else if (now - w.oddSince > 450)
            {
                SetActionById(bot, 3);
                BOT_LOG("bot %p stuck in action %d, standing -> %d", bot, a, ActionId(bot));
                w.oddSince = 0;
            }
            else if (now - w.oddSince > 250) StandStill(bot);
        }
        if (!leader || !Due(now, w.next)) continue;
        w.next = now + 3000 + rand() % 6000;
        if (rand() % 100 >= WANDER_CHANCE) continue;

        float a = (rand() % 6283) / 1000.0f;
        w.dir[0] = cosf(a); w.dir[1] = 0.0f; w.dir[2] = sinf(a);
        float dx = w.home[0] - p[0], dz = w.home[2] - p[2];
        float len = sqrtf(dx * dx + dz * dz);
        if (len > WANDER_RADIUS) { w.dir[0] = dx / len; w.dir[2] = dz / len; }

        int kind = rand() % 100;
        w.walk = kind < 70;
        w.hops = kind >= 45 ? 1 + rand() % 3 : 0;
        w.hopAt = now + (w.walk ? 200 + rand() % 500 : 0);
        w.end = now + 500 + rand() % 1500;
        if (w.walk)
        {
            FaceDir(bot, w.dir);
            SendWander(i, INPUT_MOVE, w.dir, p);
        }
    }
}
// Bot sync messages arrive with the players' P2P event packets and are handled at the start of the next frame
static const int RX_SLOTS = 32, RX_MAX = 1024;
struct RxSlot { int len; uint8_t data[RX_MAX]; };
static RxSlot g_rx[RX_SLOTS];
static int g_rxHead, g_rxCount;
CRITICAL_SECTION g_rxLock;

typedef char (__fastcall* P2PRecvFn)(void* self, void* edx, int hostId, void* ctx, char* compressed, void* data);
P2PRecvFn OrigP2PRecv;
char __fastcall HookP2PRecv(void* self, void* edx, int hostId, void* ctx, char* compressed, void* data)
{
    const uint8_t* p = 0;
    int len = 0;
    __try
    {
        if (compressed && !*compressed && data)
        {
            p = *(const uint8_t**)((char*)data + 8);
            len = *(int*)((char*)data + 0xC);
            if (!p || len < (int)sizeof(SyncHeader) || p[0] != SYNC_MAGIC) p = 0;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { p = 0; }
    if (!p) return OrigP2PRecv(self, edx, hostId, ctx, compressed, data);
    EnterCriticalSection(&g_rxLock);
    if (g_rxCount < RX_SLOTS && len <= RX_MAX)
    {
        RxSlot& s = g_rx[(g_rxHead + g_rxCount) % RX_SLOTS];
        __try { memcpy(s.data, p, len); s.len = len; g_rxCount++; }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    else g_rxDropped++;
    LeaveCriticalSection(&g_rxLock);
    return 1;
}

// ChangeMaster_Ack: sent when entering a room and whenever the master changes
typedef char (__fastcall* ChangeMasterFn)(void* self, void* edx, int a1, int a2, uint32_t* id);
ChangeMasterFn OrigChangeMaster;
char __fastcall HookChangeMaster(void* self, void* edx, int a1, int a2, uint32_t* id)
{
    uint32_t lo = 0;
    __try { lo = id ? id[0] : 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (lo != g_masterLo) BOT_LOG("room master %u%s", lo, lo == LocalLo() ? " (this game)" : "");
    g_masterLo = lo;
    return OrigChangeMaster(self, edx, a1, a2, id);
}
void SendBotHit(void* bot, void* info)
{
    RosterBot* rb = RosterOf(bot);
    if (!rb) return;
    SyncHit m;
    SyncHead(m.h, SYNC_HIT);
    m.lo = rb->lo;
    m.gen = rb->gen;
    __try
    {
        if (*(uintptr_t*)info != ADDR_ATTACK_INFO_VT) return;
        memcpy(m.info, (char*)info + 8, sizeof(m.info));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (SendSync(&m, sizeof(m), true)) g_txHits++;
}
static void SetHp(void* actor, float hp)
{
    __try { ((void (__fastcall*)(void*, void*, float))0x4BA200)(actor, 0, hp); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// A player's hit on a bot, played on the master's game with a fresh attack info like a received damage packet
static void OnBotHit(const SyncHit& m)
{
    g_rxHits++;
    if (!g_syncHost) return;
    RosterBot* rb = RosterByLo(m.lo);
    int i = rb ? BotIndex(rb->actor) : -1;
    uint32_t from;
    memcpy(&from, m.info + 8, 4);
    if (i < 0 || rb->gen != m.gen || from != m.h.sender || g_life[i].step != LIFE_ALIVE || !CanBeHit(rb->actor)) return;
    // Drop corrupt hit blobs: sender-local values inside could fault the game
    float damage = 0.0f;
    memcpy(&damage, m.info + 0x30, 4);   // CAttackInfo +0x38
    if (from == 0 || from >= BOT_ID_BASE || !(damage > 0.0f) || !(damage < 100000.0f))
    {
        BOT_LOG("bot %u: dropped a bad hit from %u (damage %g)", m.lo, from, damage);
        return;
    }
    void* bot = rb->actor;
    float before = ActorHp(bot);
    uint8_t applied = 0;
    __try
    {
        char* info = (char*)(*(void* (__cdecl**)(size_t))ADDR_OPERATOR_NEW)(ATTACK_INFO_SIZE);
        if (!info) return;
        ((void* (__fastcall*)(void*))ADDR_ATTACK_INFO_NEW)(info);
        memcpy(info + 8, m.info, sizeof(m.info));
        // Held here while the bot takes it; the bot keeps its own reference as its last hit
        *(int*)(info + 4) = 1;
        OrigApplyDamage(bot, 0, info, &applied);
        ((void (__fastcall*)(void*))(*(void***)info)[2])(info);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("bot %u: player %u's hit failed", m.lo, from); return; }
    g_hitsTaken++;
    float after = ActorHp(bot);
    if (g_hitsTaken <= 20 || after <= 0.0f)
        BOT_LOG("bot %u took player %u's hit: hp %.1f -> %.1f (applied %d)", m.lo, from, before, after, applied);
}
static void OnBotState(const uint8_t* p, int len, DWORD now)
{
    const int head = (int)sizeof(SyncHeader) + 1;
    if (len < head) return;
    int count = p[sizeof(SyncHeader)];
    if (len < head + count * (int)sizeof(SyncBot)) return;
    if (!g_rxStates++) BOT_LOG("bot state from the room master %u (%d bots)", g_masterLo, count);
    g_hostSeenAt = now;
    for (int k = 0; k < count; k++)
    {
        SyncBot b;
        memcpy(&b, p + head + k * sizeof(SyncBot), sizeof(b));
        RosterBot* rb = RosterByLo(b.lo);
        if (!rb) continue;
        HostBot& h = rb->host;
        h.at = now;
        h.gen = b.gen;
        h.flags = b.flags;
        h.action = b.action;
        h.life = b.life;
        memcpy(h.pos, b.pos, sizeof(h.pos));
        h.vel[0] = b.vel[0];
        h.vel[1] = b.vel[1];
        h.move[0] = b.move[0] / 127.0f;
        h.move[1] = b.move[1] / 127.0f;
        h.hp = b.hp / 10.0f;
        h.slot = b.slot;
        void* bot = rb->actor;
        int i = BotIndex(bot);
        if (i < 0 || !g_puppets || g_life[i].step != LIFE_ALIVE || rb->gen != h.gen) continue;
        // Puppet HP follows the master's; right after this player's own hit it is only lowered, the master's catches up
        float hp = ActorHp(bot);
        if (h.hp > 0.0f && hp > 0.0f && (hp > h.hp + 1.0f || (hp < h.hp - 1.0f && now - g_localHitAt[i] > 1000))) SetHp(bot, h.hp);
    }
}
// Button presses are played back in order, one press per frame so the game sees it before its release
static void OnBotEvent(const SyncEvent& m)
{
    g_rxEvents++;
    RosterBot* rb = RosterByLo(m.lo);
    int i = rb ? BotIndex(rb->actor) : -1;
    if (i < 0 || !g_puppets || g_life[i].step != LIFE_ALIVE || rb->gen != m.gen) return;
    Puppet& pp = g_puppet[i];
    if (pp.qCount >= PUPPET_QUEUE) { g_rxDropped++; return; }
    int s = (pp.qHead + pp.qCount++) % PUPPET_QUEUE;
    pp.qCmd[s] = m.cmd;
    memcpy(pp.qDir[s], m.dir, sizeof(m.dir));
}
static void HandleSync(const uint8_t* p, int len, DWORD now)
{
    SyncHeader h;
    memcpy(&h, p, sizeof(h));
    if (h.sender == LocalLo()) return;
    if (h.type == SYNC_HIT && len >= (int)sizeof(SyncHit))
    {
        SyncHit m;
        memcpy(&m, p, sizeof(m));
        OnBotHit(m);
        return;
    }
    // Only the current master's game speaks for the bots
    if (!g_masterLo || h.sender != g_masterLo) return;
    if (h.type == SYNC_STATE) OnBotState(p, len, now);
    else if (h.type == SYNC_WANDER && len >= (int)sizeof(SyncWander))
    {
        SyncWander m;
        memcpy(&m, p, sizeof(m));
        OnBotWander(m);
    }
    else if (h.type == SYNC_EVENT && len >= (int)sizeof(SyncEvent))
    {
        SyncEvent m;
        memcpy(&m, p, sizeof(m));
        OnBotEvent(m);
    }
}

void DrainSync(DWORD now)
{
    static RxSlot s;
    for (;;)
    {
        EnterCriticalSection(&g_rxLock);
        bool got = g_rxCount > 0;
        if (got)
        {
            s.len = g_rx[g_rxHead].len;
            memcpy(s.data, g_rx[g_rxHead].data, s.len);
            g_rxHead = (g_rxHead + 1) % RX_SLOTS;
            g_rxCount--;
        }
        LeaveCriticalSection(&g_rxLock);
        if (!got) break;
        HandleSync(s.data, s.len, now);
    }
}
static int16_t Clamp16(float v) { return (int16_t)(v < -32767.0f ? -32767.0f : v > 32767.0f ? 32767.0f : v); }
static int8_t Clamp8(float v) { return (int8_t)(v < -1.0f ? -127.0f : v > 1.0f ? 127.0f : v * 127.0f); }

// The master's game sends where its bots are and what they do, ten times a second
void BroadcastBots(DWORD now)
{
    static DWORD last;
    static void* lastActor[MAX_BOTS];
    static float lastPos[MAX_BOTS][3];
    static DWORD lastAt[MAX_BOTS];
    if (now - last < 100) return;
    last = now;
    const int head = (int)sizeof(SyncHeader) + 1;
    uint8_t buf[sizeof(SyncHeader) + 1 + MAX_BOTS * sizeof(SyncBot)];
    SyncHeader h;
    SyncHead(h, SYNC_STATE);
    memcpy(buf, &h, sizeof(h));
    int count = 0;
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        RosterBot* rb = RosterOf(bot);
        float p[3];
        if (!rb || !GetPos(bot, p)) continue;
        SyncBot b;
        memset(&b, 0, sizeof(b));
        b.lo = rb->lo;
        memcpy(b.pos, p, sizeof(p));
        if (lastActor[i] == bot && now != lastAt[i] && now - lastAt[i] <= 500)
        {
            float dt = (now - lastAt[i]) / 1000.0f;
            b.vel[0] = Clamp16((p[0] - lastPos[i][0]) / dt);
            b.vel[1] = Clamp16((p[2] - lastPos[i][2]) / dt);
        }
        lastActor[i] = bot;
        lastAt[i] = now;
        memcpy(lastPos[i], p, sizeof(p));
        if (g_sentMoveAt[i] && now - g_sentMoveAt[i] < 250)
        {
            b.flags |= HOST_WALKING;
            b.move[0] = Clamp8(g_sentMove[i][0]);
            b.move[1] = Clamp8(g_sentMove[i][1]);
        }
        b.action = (int8_t)ActionId(bot);
        b.life = (uint8_t)g_life[i].step;
        b.gen = rb->gen;
        float hp = ActorHp(bot) * 10.0f;
        b.hp = Clamp16(hp < 0.0f ? 0.0f : hp);
        int hs = HeldSlot(bot);
        b.slot = hs >= 0 ? (uint8_t)hs : 0xFF;
        memcpy(buf + head + count * sizeof(SyncBot), &b, sizeof(b));
        count++;
    }
    if (!count) return;
    buf[sizeof(SyncHeader)] = (uint8_t)count;
    if (SendSync(buf, head + count * (int)sizeof(SyncBot), false)) g_txStates++;
}
// This game takes the bots over from the master's game: living bots carry on where they are, dead ones
// wait out the rest of their respawn, and bots between lives come back where the old master had them
static void TakeOverBots(DWORD now)
{
    bool chaser = ClientRoomRule() == S4_RULE_CHASER;
    int alive = 0, down = 0, resumed = 0;
    for (int k = 0; k < MAX_ROSTER; k++)
    {
        RosterBot& b = g_roster[k];
        if (!b.used) continue;
        if ((int8_t)(b.host.gen - b.gen) > 0) b.gen = b.host.gen;
        b.resume = b.host.at && HostAlive(b.host) && !IsDriven(b.actor);
        if (b.resume) resumed++;
    }
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        if (!bot) continue;
        RosterBot* rb = RosterOf(bot);
        Life& l = g_life[i];
        g_nextAttack[i] = now + 500;
        g_unstick[i] = Unstick();
        g_roam[i] = Roam();
        g_target[i] = 0;
        g_sense[i] = Sense();
        g_team[i] = Team();
        if (l.step == LIFE_ALIVE) { alive++; continue; }
        down++;
        if (rb && rb->host.at && HostAlive(rb->host))
        {
            // Went down only on this game: back right away in the old master's spot
            l.step = LIFE_DEAD;
            l.at = now;
            rb->resume = true;
            resumed++;
        }
        else if (chaser) l.step = LIFE_ELIMINATED;
        else
        {
            DWORD due = l.at + g_respawnMs;
            l.step = LIFE_DEAD;
            l.at = Due(now, due) ? now : due;
        }
    }
    BOT_LOG("bot sync: took over %d living and %d down bots, %d come back in the old master's spot", alive, down, resumed);
}

// The master's game runs the bots, the other games show them as puppets while its state keeps coming
static DWORD g_matchStart;
void UpdateSyncMode(void* local, DWORD now)
{
    if (!local) g_matchStart = 0;
    else if (!g_matchStart) g_matchStart = now;
    bool host = local && g_masterLo && g_masterLo == LocalLo();
    bool puppets = local && !IsBotHost() && ((g_hostSeenAt && now - g_hostSeenAt < HOST_STALE_MS) || now - g_matchStart < 10000);
    if (host == g_syncHost && puppets == g_puppets) return;
    if (local)
        BOT_LOG("bot sync: %s (master %u, this game %u)", host ? "this game runs the bots" : puppets ? "bots follow the master's game" : "bots run on this game",
                g_masterLo, LocalLo());
    bool takeOver = local && g_puppets && !puppets;
    bool handOver = local && !g_puppets && puppets;
    g_syncHost = host;
    g_puppets = puppets;
    if (takeOver || handOver)
        for (int i = 0; i < MAX_BOTS; i++)
            if (g_bots[i]) { EndSwing(i, g_bots[i]); g_botNav[i] = BotNavState(); }
    if (takeOver) TakeOverBots(now);
    if (handOver)
    {
        // Puppets count a life from when it ended
        for (int k = 0; k < MAX_ROSTER; k++) g_roster[k].resume = false;
        for (int i = 0; i < MAX_BOTS; i++)
            if (g_bots[i] && g_life[i].step != LIFE_ALIVE) { g_life[i].step = LIFE_DEAD; g_life[i].at = now; }
    }
}
void LogSyncStats(DWORD now)
{
    static DWORD last;
    static uint32_t seen;
    if (now - last < 5000) return;
    last = now;
    uint32_t sum = g_txStates + g_txEvents + g_txHits + g_rxStates + g_rxEvents + g_rxHits + g_hitsTaken + g_rxDropped + g_teleports + g_txWander + g_rxWander;
    if (sum == seen) return;
    seen = sum;
    BOT_LOG("bot sync: sent %u states %u presses %u hits, got %u states %u presses %u hits (%u taken), %u dropped, %u puppet jumps, waiting room moves sent %u got %u",
            g_txStates, g_txEvents, g_txHits, g_rxStates, g_rxEvents, g_rxHits, g_hitsTaken, g_rxDropped, g_teleports, g_txWander, g_rxWander);
}
