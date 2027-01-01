// Picks where a bot goes while no enemy is in sight: spawn areas, loops around the map, or after the nearest enemy
#include <math.h>
#include <string.h>
#include <algorithm>
#include <functional>
#include <queue>
#include <vector>
#include "BotBrain.h"

static const float SNAP_RANGE     = 150.0f;   // furthest a spawn point may be from the navmesh
static const float CLUSTER_GAP    = 600.0f;   // spawn points this close together form one area
static const float CLUSTER_HEIGHT = 200.0f;
static const int   POI_WEIGHT     = 65;       // percent chance to head for a spawn area rather than roam
static const float POI_NEAR       = 300.0f;   // reaching an area of several spawns: this far past its edge
static const float POI_REACHED    = 150.0f;   // reaching a single spawn point
static const float CROWD_CHECK    = 900.0f;   // distance at which a bot sees who stands in an area
static const float CROWD_RADIUS   = 250.0f;
static const uint32_t BLOCK_MS    = 60000;    // an area found out of reach is skipped this long
static const float LEG_MIN        = 800.0f;   // path cost of a roaming stretch
static const float LEG_MAX        = 2200.0f;
static const int   DEAD_SAMPLES   = 96;       // walks grown across the map when finding the ways through it
static const float DEAD_STROLL    = 450.0f;   // how far around a spot a way through may pass for it to lead anywhere
static const float DEAD_FULL      = 0.05f;    // share of the busier ways' traffic below which a spot leads nowhere
static const float DEAD_NONE      = 0.2f;     // share above which it is on a way through
static const float DEAD_WEIGHT    = 1.2f;     // how much a roaming stretch ending where nothing lies beyond counts against it
static const float LEDGE_GAP      = 800.0f;   // how much dearer than a stretch the way off a ledge must be to go over it
static const int   LEG_POPS       = 5000;
static const float LEG_REACHED    = 120.0f;
static const float TRAIL_RADIUS   = 450.0f;
static const float HUNT_NEAR      = 1200.0f;  // a hunting bot this close to an enemy stops knowing where it is
static const float HUMAN_PULL     = 0.6f;
static const float SPREAD_RADIUS  = 600.0f;   // roaming stretches this close to a teammate or its goal count against
static const float ENEMY_POI_PULL = 2.0f;     // team play: weight of an area only other teams spawn in
static const float OWN_POI_PULL   = 0.25f;    // team play: weight of an area only the bot's own team spawns in

static const float NEAR_GAIN     = 300.0f;   // an out-of-reach goal is only approached when this much closer

// nearby: the area itself can't be walked to, pos is the closest point below or beside it on the main part of the map
struct Poi { Vec3 pos; int node; float radius; int members; bool open; uint8_t teams; bool nearby; };
static const NavMesh* g_mesh;
static Poi g_pois[BRAIN_MAX_POIS];
static int g_poiCount, g_nearby;
static std::vector<int> g_part;   // per node, which part of the map it belongs to: nodes that can walk to each other
static int g_main = -1;           // the largest part
static std::vector<float> g_reach; // per node, traffic of the busiest way through the map close by
static float g_reachLo, g_reachHi;
static float g_center[2], g_radius = 3000.0f;
static float g_spread;    // 0 lets bots bunch up, 1 keeps them furthest apart
static int g_team = -1;

void BrainSetSpread(float spread)
{
    g_spread = spread < 0.0f ? 0.0f : spread > 1.0f ? 1.0f : spread;
}

void BrainSetTeam(int key)
{
    g_team = key >= 0 && key < 8 ? key : -1;
}

static uint32_t g_seed = 0x2545F491;
static uint32_t Rnd()
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8;
}
static uint32_t Between(uint32_t lo, uint32_t hi) { return lo + Rnd() % (hi - lo + 1); }
static bool Chance(int pct) { return (int)(Rnd() % 100) < pct; }

static float Flat(const Vec3& a, const Vec3& b)
{
    float dx = a.x - b.x, dz = a.z - b.z;
    return sqrtf(dx * dx + dz * dz);
}

static bool Norm(float& x, float& z)
{
    float len = sqrtf(x * x + z * z);
    if (!(len > 0.001f)) return false;
    x /= len; z /= len;
    return true;
}

static void Turn(float* h, float rad)
{
    float c = cosf(rad), s = sinf(rad);
    float x = h[0] * c - h[1] * s, z = h[0] * s + h[1] * c;
    h[0] = x; h[1] = z;
}

// A step that kills both teams, like a drop off the edge of the map
static bool Fatal(const NavEdge& e)
{
    return (e.kills & 0x06) == 0x06;
}

static bool Usable(const NavMesh* mesh, const NavEdge& e)
{
    return e.type != NAV_WALLJUMP && !Fatal(e) && !mesh->Down(e.to);
}

// Every node a walk from the given one can end on
static void Reach(const NavMesh* mesh, int from, std::vector<uint8_t>& seen)
{
    seen.assign(mesh->NodeCount(), 0);
    std::vector<int> queue(1, from);
    seen[from] = 1;
    for (size_t k = 0; k < queue.size(); k++)
    {
        int c;
        const NavEdge* e = mesh->EdgesOf(queue[k], c);
        for (int m = 0; m < c; m++)
            if (Usable(mesh, e[m]) && !seen[e[m].to]) { seen[e[m].to] = 1; queue.push_back(e[m].to); }
    }
}

// Splits the mesh into parts whose nodes can all walk to each other; returns the largest.
// A spawn platform left by a one-way drop is a part of its own.
static int SplitParts(const NavMesh* mesh, std::vector<int>& part)
{
    int n = mesh->NodeCount();
    std::vector<std::vector<int>> back(n);
    for (int u = 0; u < n; u++)
    {
        int c;
        const NavEdge* e = mesh->EdgesOf(u, c);
        for (int k = 0; k < c; k++)
            if (Usable(mesh, e[k])) back[e[k].to].push_back(u);
    }
    // Finish order of a depth-first walk along the edges, then flood back along them in reverse
    std::vector<int> order;
    order.reserve(n);
    std::vector<uint8_t> seen(n, 0);
    std::vector<std::pair<int, int>> stack;
    for (int s = 0; s < n; s++)
    {
        if (seen[s]) continue;
        seen[s] = 1;
        stack.push_back(std::make_pair(s, 0));
        while (!stack.empty())
        {
            int u = stack.back().first;
            int c;
            const NavEdge* e = mesh->EdgesOf(u, c);
            bool deeper = false;
            while (stack.back().second < c)
            {
                const NavEdge& ed = e[stack.back().second++];
                if (!Usable(mesh, ed) || seen[ed.to]) continue;
                seen[ed.to] = 1;
                stack.push_back(std::make_pair(ed.to, 0));
                deeper = true;
                break;
            }
            if (!deeper) { order.push_back(u); stack.pop_back(); }
        }
    }
    part.assign(n, -1);
    std::vector<int> size;
    for (int k = n - 1; k >= 0; k--)
    {
        int s = order[k];
        if (part[s] >= 0) continue;
        int id = (int)size.size();
        std::vector<int> queue(1, s);
        part[s] = id;
        for (size_t j = 0; j < queue.size(); j++)
            for (int v : back[queue[j]])
                if (part[v] < 0) { part[v] = id; queue.push_back(v); }
        size.push_back((int)queue.size());
    }
    int largest = -1;
    for (int id = 0; id < (int)size.size(); id++)
        if (largest < 0 || size[id] > size[largest]) largest = id;
    return largest;
}

// How far a node is from a spot the bot wants to get near, height counting half
static float NearCost(const Vec3& v, const Vec3& spot)
{
    return Flat(v, spot) + 0.5f * fabsf(v.y - spot.y);
}

// The floor a spawn point drops a player onto: the highest node close beneath it
static int SpawnNode(const NavMesh* mesh, const Vec3& p)
{
    int best = -1;
    for (int i = 0; i < mesh->NodeCount(); i++)
    {
        const Vec3& v = mesh->Node(i);
        // High spawns (towers, rooftops): search down and take the highest floor node below
        if (Flat(v, p) > SNAP_RANGE || v.y > p.y + 300.0f || v.y < p.y - 5000.0f) continue;
        if (best < 0 || v.y > mesh->Node(best).y) best = i;
    }
    return best;
}

static float EdgeCost(const NavEdge& e)
{
    return e.type == NAV_PAD ? e.cost * NAV_PAD_WEIGHT : e.cost;
}

// How many of the map's shortest walks pass near each node. Walks are grown out from many points across
// the map; a node counts every spot reached through it. A pocket, like behind a counter or between a wall
// and an object, carries only walks ending inside it.
static void MeasureThrough(const NavMesh* mesh)
{
    int n = mesh->NodeCount();
    g_reach.assign(n, 0.0f);
    g_reachLo = g_reachHi = 0.0f;
    std::vector<int> mains;
    for (int v = 0; v < n; v++)
        if (g_main >= 0 && g_part[v] == g_main) mains.push_back(v);
    if (mains.size() < 50) return;

    const int K = DEAD_SAMPLES / 16;
    std::vector<float> through(n, 0.0f), top((size_t)n * K, 0.0f), cost(n);
    std::vector<int> parent(n), size(n), order;
    typedef std::pair<float, int> Item;
    uint32_t seed = (uint32_t)n * 2654435761u;
    for (int s = 0; s < DEAD_SAMPLES; s++)
    {
        seed = seed * 1664525u + 1013904223u;
        int src = mains[(seed >> 8) % mains.size()];
        std::fill(cost.begin(), cost.end(), 1e30f);
        order.clear();
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
        cost[src] = 0.0f;
        parent[src] = -1;
        q.push(Item(0.0f, src));
        while (!q.empty())
        {
            Item it = q.top();
            q.pop();
            if (it.first > cost[it.second]) continue;
            order.push_back(it.second);
            int c;
            const NavEdge* e = mesh->EdgesOf(it.second, c);
            for (int k = 0; k < c; k++)
            {
                if (!Usable(mesh, e[k])) continue;
                float nc = it.first + EdgeCost(e[k]);
                if (nc < cost[e[k].to]) { cost[e[k].to] = nc; parent[e[k].to] = it.second; q.push(Item(nc, e[k].to)); }
            }
        }
        for (int v : order) size[v] = 1;
        for (int k = (int)order.size() - 1; k > 0; k--) size[parent[order[k]]] += size[order[k]];
        // A walk starting inside a pocket makes the whole pocket look busy, so each node's busiest few are dropped
        for (int v : order)
        {
            float x = (float)(size[v] - 1);
            through[v] += x;
            float* t = &top[(size_t)v * K];
            if (x <= t[K - 1]) continue;
            int j = K - 1;
            while (j > 0 && t[j - 1] < x) { t[j] = t[j - 1]; j--; }
            t[j] = x;
        }
    }
    for (int v = 0; v < n; v++)
    {
        for (int j = 0; j < K; j++) through[v] -= top[(size_t)v * K + j];
        through[v] /= (float)(DEAD_SAMPLES - K);
    }

    // Each node takes the busiest walk within a short stroll of it
    std::vector<float> stroll(n, 1e30f);
    std::vector<int> touched;
    for (int a = 0; a < n; a++)
    {
        for (int t : touched) stroll[t] = 1e30f;
        touched.clear();
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
        stroll[a] = 0.0f;
        touched.push_back(a);
        q.push(Item(0.0f, a));
        float best = 0.0f;
        while (!q.empty())
        {
            Item it = q.top();
            q.pop();
            if (it.first > stroll[it.second]) continue;
            if (through[it.second] > best) best = through[it.second];
            int c;
            const NavEdge* e = mesh->EdgesOf(it.second, c);
            for (int k = 0; k < c; k++)
            {
                if (e[k].type != NAV_WALK || !Usable(mesh, e[k])) continue;
                float nc = it.first + EdgeCost(e[k]);
                if (nc > DEAD_STROLL || nc >= stroll[e[k].to]) continue;
                if (stroll[e[k].to] >= 1e29f) touched.push_back(e[k].to);
                stroll[e[k].to] = nc;
                q.push(Item(nc, e[k].to));
            }
        }
        g_reach[a] = best;
    }

    std::vector<float> sorted(g_reach);
    std::sort(sorted.begin(), sorted.end());
    float busy = sorted[(size_t)(0.75f * (n - 1))];
    if (busy < 1.0f) return;
    g_reachLo = DEAD_FULL * busy;
    g_reachHi = DEAD_NONE * busy;
}

// 1 where nothing lies beyond a spot, 0 on the ways through the map
static float DeadEnd(int node)
{
    if (node < 0 || node >= (int)g_reach.size() || !(g_reachHi > g_reachLo)) return 0.0f;
    float r = g_reach[node];
    if (r >= g_reachHi) return 0.0f;
    if (r <= g_reachLo) return 1.0f;
    return (g_reachHi - r) / (g_reachHi - g_reachLo);
}

static int Find(int* parent, int a)
{
    while (parent[a] != a) a = parent[a] = parent[parent[a]];
    return a;
}

int BrainSetMap(const NavMesh* mesh, const Vec3* spawns, const uint8_t* keys, int count, int* open)
{
    g_mesh = mesh;
    g_poiCount = 0;
    g_nearby = 0;
    g_main = -1;
    g_part.clear();
    if (open) *open = 0;
    if (!mesh || mesh->NodeCount() == 0) return 0;
    g_seed ^= (uint32_t)mesh->NodeCount() * 2654435761u;

    // Spawn points on the navmesh, each once
    static const int MAX_SPAWNS = 128;
    Vec3 pts[MAX_SPAWNS];
    int nodes[MAX_SPAWNS], np = 0;
    uint8_t teams[MAX_SPAWNS];
    for (int k = 0; k < count && np < MAX_SPAWNS; k++)
    {
        int node = SpawnNode(mesh, spawns[k]);
        if (node < 0) continue;
        uint8_t team = keys && keys[k] < 8 ? (uint8_t)(1 << keys[k]) : 0;
        int twice = -1;
        for (int m = 0; m < np && twice < 0; m++)
            if (Flat(pts[m], spawns[k]) < 50.0f && fabsf(pts[m].y - spawns[k].y) < 100.0f) twice = m;
        if (twice >= 0) { teams[twice] |= team; continue; }
        pts[np] = spawns[k];
        nodes[np] = node;
        teams[np] = team;
        np++;
    }

    // Points close together form one area
    int parent[MAX_SPAWNS];
    for (int a = 0; a < np; a++) parent[a] = a;
    for (int a = 0; a < np; a++)
        for (int b = 0; b < a; b++)
            if (Flat(pts[a], pts[b]) < CLUSTER_GAP && fabsf(pts[a].y - pts[b].y) < CLUSTER_HEIGHT)
                parent[Find(parent, a)] = Find(parent, b);
    for (int a = 0; a < np && g_poiCount < BRAIN_MAX_POIS; a++)
    {
        if (Find(parent, a) != a) continue;
        Vec3 c = { 0, 0, 0 };
        int members = 0;
        uint8_t team = 0;
        for (int b = 0; b < np; b++)
            if (Find(parent, b) == a) { c.x += pts[b].x; c.y += pts[b].y; c.z += pts[b].z; members++; team |= teams[b]; }
        c.x /= members; c.y /= members; c.z /= members;
        int best = a;
        float radius = 0;
        for (int b = 0; b < np; b++)
        {
            if (Find(parent, b) != a) continue;
            float d = Flat(pts[b], c);
            if (d > radius) radius = d;
            if (d + fabsf(pts[b].y - c.y) < Flat(pts[best], c) + fabsf(pts[best].y - c.y)) best = b;
        }
        Poi& p = g_pois[g_poiCount++];
        p.node = nodes[best];
        p.pos = mesh->Node(p.node);
        p.radius = radius;
        p.members = members;
        p.open = false;
        p.teams = team;
        p.nearby = false;
    }

    // Areas off the main part of the map, like spawn platforms left by a one-way drop, are headed for
    // from the closest point the main part has to them
    g_main = SplitParts(mesh, g_part);
    MeasureThrough(mesh);
    for (int a = 0; a < g_poiCount && g_main >= 0; a++)
    {
        Poi& p = g_pois[a];
        if (g_part[p.node] == g_main) continue;
        int best = -1;
        float bestCost = 1e30f;
        for (int k = 0; k < mesh->NodeCount(); k++)
        {
            if (g_part[k] != g_main) continue;
            float c = NearCost(mesh->Node(k), p.pos);
            if (c < bestCost) { bestCost = c; best = k; }
        }
        if (best < 0) continue;
        p.node = best;
        p.pos = mesh->Node(best);
        p.radius = 0.0f;
        p.nearby = true;
        g_nearby++;
    }

    // Areas that can be walked to and back from another area, or the only one
    std::vector<std::vector<uint8_t>> reach(g_poiCount);
    for (int a = 0; a < g_poiCount; a++) Reach(mesh, g_pois[a].node, reach[a]);
    int opened = 0;
    for (int a = 0; a < g_poiCount; a++)
    {
        bool ok = g_poiCount == 1;
        for (int b = 0; b < g_poiCount && !ok; b++)
            ok = b != a && reach[a][g_pois[b].node] && reach[b][g_pois[a].node];
        g_pois[a].open = ok;
        opened += ok;
    }
    // Disconnected areas stay usable; unreachable ones get blocked per bot (better than roaming)
    if (!opened && g_poiCount)
    {
        for (int a = 0; a < g_poiCount; a++) g_pois[a].open = true;
        opened = g_poiCount;
    }
    if (open) *open = opened;

    // Middle and size of the part of the map the areas lead to, any area's when none leads back, the whole mesh without areas
    int n = mesh->NodeCount();
    std::vector<uint8_t> part(n, g_poiCount ? 0 : 1);
    for (int a = 0; a < g_poiCount; a++)
        if (g_pois[a].open || !opened)
            for (int k = 0; k < n; k++) part[k] |= reach[a][k];
    double sx = 0, sz = 0;
    int in = 0;
    for (int k = 0; k < n; k++)
        if (part[k]) { sx += mesh->Node(k).x; sz += mesh->Node(k).z; in++; }
    if (!in) return g_poiCount;
    g_center[0] = (float)(sx / in);
    g_center[1] = (float)(sz / in);
    std::vector<float> dist;
    dist.reserve(in);
    for (int k = 0; k < n; k++)
        if (part[k])
        {
            float dx = mesh->Node(k).x - g_center[0], dz = mesh->Node(k).z - g_center[1];
            dist.push_back(sqrtf(dx * dx + dz * dz));
        }
    size_t at = dist.size() * 85 / 100;
    std::nth_element(dist.begin(), dist.begin() + at, dist.end());
    g_radius = dist[at] > 1500.0f ? dist[at] : 1500.0f;
    return g_poiCount;
}

bool BrainHasMap(const NavMesh* mesh)
{
    return mesh && mesh == g_mesh;
}

int BrainNearbyAreas()
{
    return g_nearby;
}

void BrainReset(BrainState& b, uint32_t now)
{
    b = BrainState();
    g_seed ^= now;
    b.contactAt = now;
    b.huntAfter = Between(20000, 40000);
}

static void StartRoam(BrainState& b, const float* dir, uint32_t lo, uint32_t hi, uint32_t now, const char* why)
{
    b.mode = BRAIN_ROAM;
    b.why = why;
    b.until = now + Between(lo, hi);
    b.hasGoal = false;
    b.courseAt = now + Between(4000, 8000);
    float x = dir ? dir[0] : 0.0f, z = dir ? dir[1] : 0.0f;
    if (!Norm(x, z))
    {
        float a = (Rnd() % 6283) / 1000.0f;
        x = cosf(a); z = sinf(a);
    }
    b.heading[0] = x;
    b.heading[1] = z;
    b.spin = Chance(50) ? 1 : -1;
}

// Someone other than the bot stands in the area, or when claims count, a teammate (or with wide spread anyone) is already on its way there
static bool Crowded(const Poi& p, const BrainOther* o, int count, bool claims)
{
    for (int j = 0; j < count; j++)
    {
        if (Flat(o[j].pos, p.pos) < p.radius + CROWD_RADIUS && fabsf(o[j].pos.y - p.pos.y) < 300.0f) return true;
        if (claims && (!o[j].enemy || g_spread >= 0.5f) && o[j].hasGoal && Flat(o[j].goal, p.pos) < p.radius + CROWD_RADIUS && fabsf(o[j].goal.y - p.pos.y) < 300.0f)
            return true;
    }
    return false;
}

// How much teammates, and with spread enemies too, already stand at or head for a spot
static float Taken(const Vec3& v, const BrainOther* o, int count)
{
    float taken = 0.0f, radius = SPREAD_RADIUS * (1.0f + 0.5f * g_spread);
    for (int j = 0; j < count; j++)
    {
        float w = o[j].enemy ? 0.8f * g_spread : 1.0f;
        if (w <= 0.0f) continue;
        if (Flat(o[j].pos, v) < radius && fabsf(o[j].pos.y - v.y) < 300.0f) taken += 0.5f * w;
        if (o[j].hasGoal && Flat(o[j].goal, v) < radius && fabsf(o[j].goal.y - v.y) < 300.0f) taken += 0.6f * w;
    }
    return taken;
}

static bool InArea(const Poi& p, const Vec3& pos)
{
    float reach = p.members > 1 ? p.radius + POI_NEAR : POI_REACHED;
    return Flat(p.pos, pos) < reach && fabsf(p.pos.y - pos.y) < 300.0f;
}

// An open area other than the last one and the one the bot is in, empty ones first; far ones are likelier,
// so a base with several spawn points does not keep its own team touring it, and in team play other teams' areas more so
static int PickPoi(const BrainState& b, const Vec3& pos, const BrainOther* o, int count, uint32_t now)
{
    int free[BRAIN_MAX_POIS], busy[BRAIN_MAX_POIS], nf = 0, nb = 0;
    for (int a = 0; a < g_poiCount; a++)
    {
        const Poi& p = g_pois[a];
        if (!p.open || a == b.poi || (b.blocked[a] && (int)(now - b.blocked[a]) < 0) || InArea(p, pos)) continue;
        if (Crowded(p, o, count, true)) busy[nb++] = a;
        else free[nf++] = a;
    }
    const int* from = nf ? free : busy;
    int n = nf ? nf : nb;
    if (!n) return -1;
    float total = 0.0f, weight[BRAIN_MAX_POIS];
    uint8_t own = g_team >= 0 ? (uint8_t)(1 << g_team) : 0;
    for (int k = 0; k < n; k++)
    {
        const Poi& p = g_pois[from[k]];
        weight[k] = Flat(p.pos, pos) + 1.0f;
        if (own && p.teams)
        {
            bool mine = (p.teams & own) != 0, theirs = (p.teams & ~own) != 0;
            if (theirs && !mine) weight[k] *= ENEMY_POI_PULL;
            else if (mine && !theirs) weight[k] *= OWN_POI_PULL;
        }
        total += weight[k];
    }
    float roll = (Rnd() % 10000) / 10000.0f * total;
    for (int k = 0; k < n; k++)
    {
        roll -= weight[k];
        if (roll < 0.0f) return from[k];
    }
    return from[n - 1];
}

static void Choose(BrainState& b, const Vec3& pos, const BrainOther* o, int count, uint32_t now, const char* why)
{
    int pick = Chance(POI_WEIGHT - (int)(30.0f * g_spread)) ? PickPoi(b, pos, o, count, now) : -1;
    if (pick < 0)
    {
        StartRoam(b, b.mode == BRAIN_ROAM ? b.heading : 0, 15000, 35000, now, why);
        return;
    }
    b.mode = BRAIN_POI;
    b.why = why;
    b.poi = pick;
    b.until = now + Between(35000, 55000);
    b.goal = g_pois[pick].pos;
    b.hasGoal = true;
    b.nearing = false;
}

// The node the bot can walk to that comes closest to a spot it can't reach, -1 when none gets it much closer
static int Closest(const NavMesh* mesh, const Vec3& pos, const Vec3& spot)
{
    int start = mesh->Nearest(pos);
    if (start < 0) return -1;
    std::vector<uint8_t> seen;
    Reach(mesh, start, seen);
    int best = -1;
    float bestCost = NearCost(pos, spot) - NEAR_GAIN;
    for (int k = 0; k < mesh->NodeCount(); k++)
    {
        if (!seen[k]) continue;
        float c = NearCost(mesh->Node(k), spot);
        if (c < bestCost) { bestCost = c; best = k; }
    }
    return best;
}

static void StartHunt(BrainState& b, uint32_t now)
{
    b.mode = BRAIN_HUNT;
    b.why = "no enemy seen for a while";
    b.until = now + Between(15000, 30000);
    b.hasGoal = false;
}

// A stretch of navmesh a short walk away along the way the bot is going, round the middle of the map,
// pulled back in near the edges and away from where it went lately and from teammates.
// Off the main part of the map (a spawn platform with a one-way drop) the stretch ends on the main part.
static bool NewLeg(BrainState& b, const NavMesh* mesh, const Vec3& pos, const BrainOther* o, int count, uint32_t now,
                   bool escape = true)
{
    int start = mesh->Nearest(pos);
    if (start < 0) return false;
    bool pocket = escape && g_main >= 0 && start < (int)g_part.size() && g_part[start] != g_main;
    float rx = pos.x - g_center[0], rz = pos.z - g_center[1];
    float r = sqrtf(rx * rx + rz * rz);
    if (!Norm(rx, rz)) { rx = 0; rz = 0; }
    float pull = (r - 0.5f * g_radius) / (0.5f * g_radius);
    pull = 0.6f * (pull < 0 ? 0 : pull > 1 ? 1 : pull);
    float wx = b.heading[0] * 0.55f - rz * b.spin * 0.45f - rx * pull;
    float wz = b.heading[1] * 0.55f + rx * b.spin * 0.45f - rz * pull;
    if (!Norm(wx, wz)) { wx = b.heading[0]; wz = b.heading[1]; }

    // Cheapest walks out from the bot, scoring each node in the wanted range
    static std::vector<float> cost;
    static std::vector<uint32_t> mark;
    static std::vector<uint8_t> hop;
    static uint32_t stamp;
    int n = mesh->NodeCount();
    if ((int)cost.size() != n) { cost.assign(n, 0); mark.assign(n, 0); hop.assign(n, 0); stamp = 0; }
    stamp++;
    typedef std::pair<float, int> Item;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    cost[start] = 0;
    mark[start] = stamp;
    hop[start] = 0;
    open.push(Item(0.0f, start));
    int best = -1, farthest = -1, pops = 0;
    float bestScore = -1e9f;
    // Once everything a short walk away is used up and the only ways on are long drops or jumps,
    // the stretch goes over one and is measured from where that lands
    float limit = pocket ? 1e30f : LEG_MAX, from = 0.0f;
    while (!open.empty() && pops < LEG_POPS)
    {
        Item it = open.top();
        open.pop();
        int u = it.second;
        if (it.first > cost[u]) continue;
        bool onMain = !pocket || g_part[u] == g_main;
        if (pocket && onMain && from <= 0.0f)
        {
            from = it.first > 1.0f ? it.first : 1.0f;
            limit = from + LEG_MAX;
        }
        if (it.first > limit)
        {
            if (from > 0.0f || it.first < LEG_MAX + LEDGE_GAP) break;
            from = it.first;
            limit = from + LEG_MAX;
            best = farthest = -1;
            bestScore = -1e9f;
        }
        pops++;
        const Vec3& v = mesh->Node(u);
        if (onMain && it.first - from >= 250.0f) farthest = u;
        if (onMain && it.first - from >= LEG_MIN)
        {
            float dx = v.x - pos.x, dz = v.z - pos.z, d = sqrtf(dx * dx + dz * dz);
            float score = (d > 1.0f ? (dx * wx + dz * wz) / d : 0.0f) + (Rnd() % 500) / 1000.0f;
            for (int k = 0; k < b.trailCount; k++)
                if (Flat(b.trail[k], v) < TRAIL_RADIUS) { score -= 0.7f; break; }
            if (d < 300.0f) score -= 0.5f;
            // Roaming keeps to the floor: tops of objects and climbs count against a stretch
            if (mesh->BlastOf(u) >= 0) score -= 0.6f;
            if (hop[u]) score -= 0.4f;
            // Stretches ending where nothing lies beyond, like behind a counter, lead nowhere
            score -= DEAD_WEIGHT * DeadEnd(u);
            score -= Taken(v, o, count);
            if (score > bestScore) { bestScore = score; best = u; }
        }
        int c;
        const NavEdge* e = mesh->EdgesOf(u, c);
        for (int m = 0; m < c; m++)
        {
            int to = e[m].to;
            if (mesh->Down(to) || e[m].type == NAV_WALLJUMP || Fatal(e[m])) continue;
            float nc = it.first + (e[m].type == NAV_PAD ? e[m].cost * NAV_PAD_WEIGHT : e[m].cost);
            if (mark[to] == stamp && nc >= cost[to]) continue;
            mark[to] = stamp;
            cost[to] = nc;
            hop[to] = hop[u] || e[m].type == NAV_JUMP || e[m].type == NAV_BREAK;
            open.push(Item(nc, to));
        }
    }
    if (best < 0) best = farthest;
    if (best < 0) return pocket ? NewLeg(b, mesh, pos, o, count, now, false) : false;

    const Vec3& g = mesh->Node(best);
    b.goal = g;
    b.hasGoal = true;
    float walk = pocket ? cost[best] : cost[best] - from;
    b.legUntil = now + 3000 + (uint32_t)(walk * 6.0f) + (from > 0.0f ? 4000 : 0);
    b.trail[b.trailCount < BRAIN_TRAIL ? b.trailCount++ : (int)(Rnd() % BRAIN_TRAIL)] = g;
    // The heading drifts along with the stretches taken, so the bot works its way round
    float lx = g.x - pos.x, lz = g.z - pos.z;
    if (Norm(lx, lz))
    {
        float hx = b.heading[0] * 0.6f + lx * 0.4f, hz = b.heading[1] * 0.6f + lz * 0.4f;
        if (Norm(hx, hz)) { b.heading[0] = hx; b.heading[1] = hz; }
    }
    return true;
}

void BrainContact(BrainState& b, uint32_t now)
{
    b.contactAt = now;
    if (b.mode == BRAIN_HUNT)
    {
        float h[2] = { b.heading[0], b.heading[1] };
        StartRoam(b, h, 10000, 20000, now, "found an enemy");
    }
}

void BrainLost(BrainState& b, const float* dir, uint32_t now)
{
    b.contactAt = now;
    StartRoam(b, dir, 10000, 20000, now, "lost sight of the enemy");
}

void BrainEscape(BrainState& b, const float* dir, uint32_t now)
{
    b.contactAt = now;
    StartRoam(b, dir, 15000, 25000, now, "getting away from a crowded spawn");
    b.courseAt = now + Between(8000, 12000);
}

static bool Same(const Vec3& a, const Vec3& b)
{
    return Flat(a, b) < 1.0f && fabsf(a.y - b.y) < 1.0f;
}

bool BrainGoal(BrainState& b, const NavMesh* mesh, const Vec3& pos, const BrainOther* o, int count,
               bool atGoal, bool unreachable, uint32_t now, Vec3& goal)
{
    if (!mesh || mesh != g_mesh || mesh->NodeCount() == 0) return false;
    if (!b.huntAfter) BrainReset(b, now);

    // Nearest enemy to go after, players count as nearer than bots, and how close the closest one is
    int near = -1;
    float nearCost = 1e30f, closest = 1e30f;
    for (int j = 0; j < count; j++)
    {
        if (!o[j].enemy) continue;
        float dy = fabsf(o[j].pos.y - pos.y), d = Flat(pos, o[j].pos) + dy;
        float c = (d + dy) * (o[j].human ? HUMAN_PULL : 1.0f);
        if (c < nearCost) { nearCost = c; near = j; }
        if (d < closest) closest = d;
    }

    // How walking went only counts for the goal it was walking to
    Vec3 before = b.goal;
    bool hadGoal = b.hasGoal;

    if (b.mode == BRAIN_NONE) Choose(b, pos, o, count, now, "start");
    // Long without seeing anyone: go after the nearest enemy from anywhere, never with one close by
    uint32_t huntWait = (uint32_t)(b.huntAfter * (1.0f + 0.75f * g_spread));
    if (b.mode != BRAIN_HUNT && near >= 0 && closest > HUNT_NEAR && now - b.contactAt > huntWait) StartHunt(b, now);

    if (b.mode == BRAIN_HUNT)
    {
        if (near < 0) { b.contactAt = now; Choose(b, pos, o, count, now, "nobody left to hunt"); }
        else if (closest <= HUNT_NEAR)
        {
            float dir[2] = { o[near].pos.x - pos.x, o[near].pos.z - pos.z };
            b.contactAt = now;
            b.huntAfter = Between(20000, 40000);
            StartRoam(b, dir, 10000, 20000, now, "close to an enemy");
        }
        else if ((int)(now - b.until) >= 0)
        {
            if (Chance(35)) b.until = now + Between(8000, 15000);
            else
            {
                b.contactAt = now;
                b.huntAfter = Between(20000, 40000);
                Choose(b, pos, o, count, now, "gave up the hunt");
            }
        }
        if (b.mode == BRAIN_HUNT)
        {
            goal = o[near].pos;
            b.goal = goal;
            b.hasGoal = true;
            return true;
        }
    }

    if (b.mode == BRAIN_POI)
    {
        const Poi& p = g_pois[b.poi];
        float d = Flat(p.pos, pos);
        float travel[2] = { p.pos.x - pos.x, p.pos.z - pos.z };
        bool same = hadGoal && b.hasGoal && Same(b.goal, before);
        if (mesh->Down(p.node))
        {
            // Broken floor under the area: skip it like an unreachable one
            b.blocked[b.poi] = now + BLOCK_MS;
            if (!b.blocked[b.poi]) b.blocked[b.poi] = 1;
            Choose(b, pos, o, count, now, "spawn area broken");
        }
        else if (same && unreachable)
        {
            // Walks as close as it can get first, gives up on the area only when that fails too
            int spot = b.nearing ? -1 : Closest(mesh, pos, p.pos);
            if (spot >= 0)
            {
                b.goal = mesh->Node(spot);
                b.nearing = true;
                b.why = "spawn area out of reach, going close to it";
            }
            else
            {
                b.blocked[b.poi] = now + BLOCK_MS;
                if (!b.blocked[b.poi]) b.blocked[b.poi] = 1;
                Choose(b, pos, o, count, now, "spawn area out of reach");
            }
        }
        else if (b.nearing && same && atGoal)
            StartRoam(b, travel, 15000, 35000, now, "got as close as it can to the spawn area");
        else if (d < CROWD_CHECK && Crowded(p, o, count, false))
            StartRoam(b, travel, 15000, 35000, now, "spawn area taken");
        else if ((p.members > 1 || p.nearby) && InArea(p, pos))
            StartRoam(b, travel, 15000, 35000, now, p.nearby ? "reached the spot nearest a spawn area" : "reached spawn area");
        else if (InArea(p, pos) || (same && atGoal))
            Choose(b, pos, o, count, now, "reached spawn point");
        else if ((int)(now - b.until) >= 0)
            Choose(b, pos, o, count, now, "spawn area took too long");
        if (b.mode == BRAIN_POI)
        {
            goal = b.goal;
            return true;
        }
    }

    // Roaming
    if ((int)(now - b.until) >= 0)
    {
        Choose(b, pos, o, count, now, "roamed long enough");
        if (b.mode == BRAIN_POI) { goal = b.goal; return true; }
    }
    if ((int)(now - b.courseAt) >= 0)
    {
        b.courseAt = now + Between(4000, 8000);
        int roll = (int)(Rnd() % 100);
        if (roll < 30)
        {
            // The new heading shapes the next stretch; the one being walked is finished first
            float a = Between(20, 60) * 0.0174533f;
            Turn(b.heading, Chance(50) ? a : -a);
        }
        else if (roll < 40) b.spin = -b.spin;
    }
    bool same = hadGoal && b.hasGoal && Same(b.goal, before);
    if (b.hasGoal && ((same && (atGoal || unreachable)) || (int)(now - b.legUntil) >= 0 ||
                      (Flat(b.goal, pos) < LEG_REACHED && fabsf(b.goal.y - pos.y) < 200.0f)))
        b.hasGoal = false;
    if (!b.hasGoal)
    {
        if ((int)(now - b.waitUntil) < 0) return false;
        if (!NewLeg(b, mesh, pos, o, count, now)) { b.waitUntil = now + 1000; return false; }
    }
    goal = b.goal;
    return true;
}

const char* BrainModeName(int mode)
{
    switch (mode)
    {
    case BRAIN_POI: return "spawn area";
    case BRAIN_ROAM: return "roam";
    case BRAIN_HUNT: return "hunt";
    }
    return "none";
}
