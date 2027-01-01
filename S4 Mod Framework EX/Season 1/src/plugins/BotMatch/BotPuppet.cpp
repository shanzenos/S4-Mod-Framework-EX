// Puppet playback: bots shown for the room master's game follow its state and replay its input.
// Moved out of BotMatch.cpp.
#include <windows.h>
#include <string.h>
#include <math.h>
#include "BotShared.h"

static bool IsPress(int cmd) { return cmd == INPUT_ATTACK1_DOWN || cmd == INPUT_MELEE_WEAK || cmd == INPUT_ATTACK2_DOWN; }
// The puppet looks where the master's bot looked when it pressed
static void PuppetAim(int i, void* bot, const float* d, DWORD now, bool snap)
{
    float p[3];
    if (!GetPos(bot, p)) return;
    float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!_finite(len) || len < 0.01f) return;
    float eye[3] = { p[0], p[1] + EYE_HEIGHT, p[2] };
    float want[3] = { eye[0] + d[0] / len * 1000.0f, eye[1] + d[1] / len * 1000.0f, eye[2] + d[2] / len * 1000.0f };
    TrackAim(i, eye, want, now, snap);
}

static void ApplyHostInput(int i, void* bot, int cmd, const float* d, DWORD now)
{
    Puppet& pp = g_puppet[i];
    float dir[3] = { d[0], d[1], d[2] }, zero[3] = { 0, 0, 0 };
    // Melee swings start from a standstill, guns fire on the move
    if (pp.walking && IsPress(cmd) && !HoldsGun(i, bot)) { SendInput(bot, INPUT_STOP, zero); pp.walking = false; }
    if (cmd >= INPUT_ATTACK1_HOLD && cmd <= INPUT_ATTACK2_TAP) PuppetAim(i, bot, dir, now, IsPress(cmd));
    float flen = sqrtf(dir[0] * dir[0] + dir[2] * dir[2]);
    if (_finite(flen) && flen > 0.01f)
    {
        float flat[3] = { dir[0] / flen, 0.0f, dir[2] / flen };
        FaceDir(bot, flat);
    }
    SendInput(bot, cmd, dir);
    if (cmd == INPUT_ATTACK1_DOWN) { pp.hold1 = true; pp.holdAt = now; memcpy(pp.holdDir, dir, sizeof(dir)); }
    else if (cmd == INPUT_ATTACK1_HOLD && pp.hold1) memcpy(pp.holdDir, dir, sizeof(dir));
    else if (cmd == INPUT_ATTACK1_END) pp.hold1 = false;
    else if (cmd == INPUT_ATTACK2_DOWN) { pp.hold2 = true; pp.holdAt = now; memcpy(pp.holdDir, dir, sizeof(dir)); }
    else if (cmd == INPUT_ATTACK2_TAP || cmd == INPUT_ATTACK2_END) pp.hold2 = false;
    if (cmd >= INPUT_ATTACK1_DOWN && cmd <= INPUT_ATTACK2_TAP) pp.attackUntil = now + 300;
}

// Keeps a puppet on the master's bot: walks the way it walks, eases back onto its path, and only jumps
// to its spot when it has been far off for a moment
static void FollowHost(int i, void* bot, RosterBot* rb, int st, bool pressed, DWORD now)
{
    Puppet& pp = g_puppet[i];
    const HostBot& h = rb->host;
    float zero[3] = { 0, 0, 0 };
    float p[3];
    if (!GetPos(bot, p)) return;
    DWORD age = now - h.at;
    float ahead = (age < 200 ? age : 200) / 1000.0f;
    float t[3] = { h.pos[0] + h.vel[0] * ahead, h.pos[1], h.pos[2] + h.vel[1] * ahead };
    float dx = t[0] - p[0], dz = t[2] - p[2], dy = h.pos[1] - p[1];
    float err = sqrtf(dx * dx + dz * dz);
    bool air = h.action == STATE_AIRBORNE || st == STATE_AIRBORNE;
    DWORD dt = pp.tickAt && now - pp.tickAt < 100 ? now - pp.tickAt : 16;
    pp.tickAt = now;
    bool off = err > 350.0f || fabsf(dy) > (air ? 600.0f : 250.0f);
    if (!off) pp.farSince = 0;
    else if (!pp.farSince) pp.farSince = now ? now : 1;
    if (off && (err > 900.0f || now - pp.farSince > 300))
    {
        if (g_teleports < 30)
            BOT_LOG("bot %u: puppet jumped to the master's spot, off by %.0f across and %.0f up (master action %d, puppet action %d)",
                    rb->lo, err, dy, h.action, st);
        MoveActor(bot, h.pos);
        g_teleports++;
        pp.farSince = 0;
        return;
    }
    // Each frame the puppet is drawn a little onto the master's path while both stand on the same floor
    if (err > 8.0f && !air && fabsf(dy) < 40.0f)
    {
        float k = dt * 0.006f;
        if (k > 0.5f) k = 0.5f;
        float sx = dx * k, sz = dz * k;
        float step = sqrtf(sx * sx + sz * sz);
        if (step > 12.0f) { sx *= 12.0f / step; sz *= 12.0f / step; }
        float q[3] = { p[0] + sx, p[1], p[2] + sz };
        MoveActor(bot, q);
    }
    bool gunHeld = HoldsGun(i, bot);
    if (pressed || (!gunHeld && (pp.hold1 || pp.hold2 || !Due(now, pp.attackUntil)))) return;
    float d[3] = { 0, 0, 0 };
    if (h.flags & HOST_WALKING) { d[0] = h.move[0] + dx / 150.0f; d[2] = h.move[1] + dz / 150.0f; }
    else if (err > 40.0f) { d[0] = dx; d[2] = dz; }
    float len = sqrtf(d[0] * d[0] + d[2] * d[2]);
    if (len > 0.01f)
    {
        d[0] /= len;
        d[2] /= len;
        SendInput(bot, INPUT_MOVE, d);
        pp.walking = true;
    }
    else if (pp.walking) { SendInput(bot, INPUT_STOP, zero); pp.walking = false; }
    // Runs while the master's bot runs
    if (h.action == STATE_FASTRUN)
    {
        if ((st == STATE_NORMAL || st == STATE_MOVING) && len > 0.01f && Due(now, pp.runAt))
        {
            SendInput(bot, INPUT_FASTRUN, d);
            pp.runAt = now + 400;
        }
    }
    else if (st == STATE_FASTRUN)
    {
        SendInput(bot, INPUT_FASTRUN_END, d);
        if (pp.walking) SendInput(bot, INPUT_MOVE, d);
    }
}

// Puppets: walk toward where the master's bot is, press what it pressed, go down and come back with it
void DrivePuppets(DWORD now)
{
    float zero[3] = { 0, 0, 0 };
    for (int i = 0; i < MAX_BOTS; i++)
    {
        void* bot = g_bots[i];
        RosterBot* rb = RosterOf(bot);
        if (!bot || !rb) continue;
        Puppet& pp = g_puppet[i];
        Life& l = g_life[i];
        const HostBot& h = rb->host;
        bool fresh = HostFresh(*rb, now);
        if (l.step == LIFE_HELD || l.step == LIFE_ELIMINATED) { l.step = LIFE_DEAD; l.at = now; }
        if (l.step != LIFE_ALIVE)
        {
            if (g_resultIn || !fresh || !HostAlive(h) || !Due(now, pp.retryAt)) continue;
            if (h.gen != rb->gen || now - l.at > 3000)
            {
                if (RespawnFresh(i, bot, now)) BOT_LOG("bot %u comes back with the master's (life %u)", rb->lo, h.gen);
                else pp.retryAt = now + 1000;
            }
            continue;
        }
        int st = ActionId(bot);
        if (st == STATE_DEATH || st == STATE_GHOST || st == STATE_DESTRUCTION)
        {
            // Only the master's game counts it; a puppet that went down early comes back if the master's bot lives
            EndSwing(i, bot);
            l.step = LIFE_DEAD;
            l.at = now;
            BOT_LOG("bot %u went down on this game (state %d), the master's game decides", rb->lo, st);
            continue;
        }
        if (fresh && (h.gen != rb->gen || !HostAlive(h)))
        {
            EndSwing(i, bot);
            bool ok = EnterState(bot, h.action == STATE_GHOST ? STATE_GHOST : STATE_DEATH);
            l.step = LIFE_DEAD;
            l.at = now;
            BOT_LOG("bot %u down on the master's game (action %d life %d), puppet down %d", rb->lo, h.action, h.life, ok);
            continue;
        }
        if (st == STATE_RESULT) continue;

        bool pressed = false;
        while (pp.qCount)
        {
            int s = pp.qHead;
            pp.qHead = (pp.qHead + 1) % PUPPET_QUEUE;
            pp.qCount--;
            ApplyHostInput(i, bot, pp.qCmd[s], pp.qDir[s], now);
            if (IsPress(pp.qCmd[s])) { pressed = true; break; }
        }
        // A release that never arrives does not keep the button down
        if ((pp.hold1 || pp.hold2) && now - pp.holdAt > 1500)
        {
            if (pp.hold1) SendInput(bot, INPUT_ATTACK1_END, pp.holdDir);
            if (pp.hold2) SendInput(bot, INPUT_ATTACK2_END, pp.holdDir);
            pp.hold1 = pp.hold2 = false;
        }
        if (pp.hold1) PuppetAim(i, bot, pp.holdDir, now, false);
        // The puppet holds the weapon slot the master's bot holds
        int hs = HeldSlot(bot);
        if (fresh && h.slot < 3 && !pp.hold1 && !pp.hold2 && hs != h.slot)
        {
            if (!pp.slotAt) pp.slotAt = now + 1000;
            else if (Due(now, pp.slotAt))
            {
                if (++pp.slotTries > 2)
                {
                    SelectSlot(bot, h.slot);
                    BOT_LOG("bot %u: puppet slot %d selected directly (held %d)", rb->lo, h.slot, HeldSlot(bot));
                    pp.slotTries = 0;
                }
                else SendInput(bot, INPUT_SLOT1 + h.slot, zero);
                pp.slotAt = now + 1000;
            }
        }
        else { pp.slotAt = 0; pp.slotTries = 0; }
        if (fresh) FollowHost(i, bot, rb, st, pressed, now);
        else if (pp.walking) { SendInput(bot, INPUT_STOP, zero); pp.walking = false; }
        if (pp.hold1) SendInput(bot, INPUT_ATTACK1_HOLD, pp.holdDir);
        if (pp.hold2) SendInput(bot, INPUT_ATTACK2_HOLD, pp.holdDir);
    }
}
