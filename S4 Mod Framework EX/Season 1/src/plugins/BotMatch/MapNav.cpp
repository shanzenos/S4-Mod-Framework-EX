#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string>
#include <thread>
#include <mutex>
#include <vector>
#include "MapNav.h"
#include "Vfs.h"
#include "Scn.h"
#include "Blasts.h"

static void (*g_log)(const char*);
static std::string g_dir;           // <plugins>\BotMatch\navmesh (dir)
static std::string g_altDir;        // %LOCALAPPDATA%\S4ModEX\BotMatch\navmesh (Defender-friendly fallback)

typedef std::vector<std::vector<Vec3>> Pivots;

static std::mutex g_lock;           // guards everything below
static unsigned g_generation;
static std::vector<std::string> g_scenes;
static NavMesh* g_current;
static NavMesh* g_ready;
static Vec3 g_net[3];          // goal centres, 1 = alpha, 2 = beta
static bool g_netSet[3];
// Keep the old mesh/sight one promotion longer: callers cache the pointer for the frame
static NavMesh* g_retired;
static Sight* g_currentSight;
static Sight* g_readySight;
static Sight* g_retiredSight;
static Pivots g_currentPivots;
static Pivots g_readyPivots;
static std::vector<Vec3> g_currentBounds;   // lowest and highest corner of each destructible mesh
static std::vector<Vec3> g_readyBounds;

// Game thread only
static std::vector<uint8_t> g_broken;   // per destructible mesh of the current map
static uint32_t g_blastCheck;
static bool g_blastLogged;

static std::mutex g_buildLock;      // one build at a time, the resource index is opened once
static bool g_vfsOpen;

static void Log(const char* fmt, ...)
{
    if (!g_log) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_log(buf);
}

static std::string Lower(const char* s)
{
    std::string r;
    for (; *s; s++) r += (char)tolower((unsigned char)*s);
    return r;
}

// Scenes with no collision worth reading
static bool IsIgnored(const std::string& path)
{
    std::string p = Lower(path.c_str());
    return p.find("standby") != std::string::npos || p.find("occlusion") != std::string::npos ||
           p.find("rendertarget") != std::string::npos;
}

static std::string Stem(const std::string& path)
{
    size_t s = path.find_last_of("/\\");
    std::string n = s == std::string::npos ? path : path.substr(s + 1);
    size_t dot = n.find_last_of('.');
    return Lower((dot == std::string::npos ? n : n.substr(0, dot)).c_str());
}

static std::string GameDir()
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, MAX_PATH);
    std::string s = path;
    return s.substr(0, s.find_last_of('\\'));
}

static uint64_t Fnv(uint64_t h, const void* data, size_t n)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

static NavBox ToNavBox(const ScnBox& b)
{
    NavBox n;
    n.center = b.center;
    for (int k = 0; k < 3; k++) { n.axis[k] = b.axis[k]; n.half[k] = b.half[k]; }
    return n;
}

// Jump pads launch along their power box's z row, as strong as that box's z size; a steered pad only lifts.
// Limited areas kill every team but the one their name starts with.
static void AddBoxes(NavMesh& mesh, const std::vector<ScnBox>& boxes, const Sight* sight, const std::vector<Tri>& wires)
{
    std::vector<NavPad> pads;
    std::vector<NavArea> areas;
    for (const ScnBox& b : boxes)
    {
        std::string name = Lower(b.name.c_str());
        bool dir = name.compare(0, 8, "jump_dir") == 0, steer = name.compare(0, 9, "jump_char") == 0;
        if (dir || steer)
        {
            const ScnBox* power = 0;
            for (const ScnBox& c : boxes)
                if (c.parent == b.name && &c != &b) { power = &c; break; }
            if (!power) { Log("jump pads: %s has no power box", b.name.c_str()); continue; }
            NavPad pad;
            pad.box = ToNavBox(b);
            pad.steer = steer;
            float strength = power->size[2];
            if (steer) pad.vel = { 0.0f, strength, 0.0f };
            else pad.vel = { power->row[2].x * strength, power->row[2].y * strength, power->row[2].z * strength };
            pads.push_back(pad);
            Log("jump pads: %s at %.0f %.0f %.0f, %s %.0f %.0f %.0f", b.name.c_str(), b.center.x, b.center.y, b.center.z,
                steer ? "lifts" : "launches", pad.vel.x, pad.vel.y, pad.vel.z);
        }
        else if (name.find("limit") != std::string::npos)
        {
            NavArea area;
            area.box = ToNavBox(b);
            bool one = name.compare(0, 3, "red") == 0 || name.compare(0, 5, "alpha") == 0;
            bool two = name.compare(0, 4, "blue") == 0 || name.compare(0, 4, "beta") == 0;
            area.team = one ? 1 : two ? 2 : 3;
            areas.push_back(area);
        }
    }
    // Wall jumps before areas so kicks across a deadly area get marked like any other step
    DWORD wt = GetTickCount();
    int wallJumps = mesh.AddWallJumps(sight);
    Log("wall jumps: %d added in %u ms", wallJumps, (unsigned)(GetTickCount() - wt));
    // Areas first so no launch counts as landing where every team dies
    mesh.SetAreas(areas);
    // Electric wires kill on touch, they are not just an area box
    mesh.SetHazards(wires, 120.0f);
    int edges = mesh.EdgeCount();
    mesh.AddPads(pads, sight);
    if (!pads.empty()) Log("jump pads: %d of %u pads lead somewhere, %d launches", mesh.PadCount(), (unsigned)pads.size(), mesh.EdgeCount() - edges);
    for (const NavArea& a : areas)
    {
        int inside = 0;
        for (int i = 0; i < mesh.NodeCount(); i++)
        {
            const Vec3& n = mesh.Node(i);
            if (a.box.Inside({ n.x, n.y + 60.0f, n.z }, 40.0f)) inside++;
        }
        Log("limited areas: team %d area at %.0f %.0f %.0f covers %d nodes", a.team, a.box.center.x, a.box.center.y, a.box.center.z, inside);
    }
}

static void Build(std::vector<std::string> scenes, unsigned generation)
{
    std::lock_guard<std::mutex> one(g_buildLock);
    if (!g_vfsOpen) g_vfsOpen = VfsOpen(GameDir().c_str());
    if (!g_vfsOpen) { Log("navmesh: could not open the resource index"); return; }

    uint64_t stamp = 14695981039346656037ULL;
    for (const std::string& s : scenes)
    {
        uint64_t v = VfsStamp(s.c_str());
        stamp = Fnv(stamp, &v, sizeof(v));
    }
    std::string key = Stem(scenes[0]);
    char hex[16];
    sprintf(hex, "_%08x", (unsigned)Fnv(14695981039346656037ULL, key.data(), key.size()) ^ (unsigned)stamp);
    std::string file = g_dir + key + hex + ".nav";
    std::string alt = g_altDir.empty() ? file : g_altDir + key + hex + ".nav";

    DWORD t0 = GetTickCount();
    std::vector<Tri> tris, blasts, shots, wires;
    std::vector<int> blastMesh;
    std::vector<ScnBox> boxes;
    Pivots pivots;
    for (const std::string& s : scenes)
    {
        std::vector<uint8_t> data;
        if (!VfsRead(s.c_str(), data)) { Log("navmesh: %s not found", s.c_str()); continue; }
        size_t before = tris.size(), blastBefore = blasts.size(), shotBefore = shots.size(), wireBefore = wires.size();
        bool whole = ScnLoadCollision(data.data(), data.size(), tris, &blasts, &shots, &blastMesh, &pivots, &boxes, &wires);
        Log("navmesh: %s: %u collision, %u destructible, %u shot-only, %u wire triangles%s", s.c_str(), (unsigned)(tris.size() - before),
            (unsigned)(blasts.size() - blastBefore), (unsigned)(shots.size() - shotBefore), (unsigned)(wires.size() - wireBefore),
            whole ? "" : " (parse stopped early)");
    }
    // Goal centres for Touchdown: the net boxes, team 1 = alpha, 2 = beta
    Vec3 nets[3] = {};
    bool netSet[3] = {};
    for (const ScnBox& b : boxes)
    {
        std::string nm = Lower(b.name.c_str());
        int team = nm.find("alpha_net") != std::string::npos ? 1 : nm.find("beta_net") != std::string::npos ? 2 : 0;
        if (team && !netSet[team]) { nets[team] = b.center; netSet[team] = true; }
    }

    // Sight is blocked by everything that stops a shot: walls, floors, destructible objects and shot-only meshes
    std::vector<Tri> solid(tris);
    solid.insert(solid.end(), blasts.begin(), blasts.end());
    solid.insert(solid.end(), shots.begin(), shots.end());
    Sight* sight = new Sight;
    sight->Build(solid);
    Log("sight: %d triangles", sight->TriCount());

    NavMesh* mesh = new NavMesh;
    bool loaded = mesh->Load(file.c_str(), stamp);
    if (!loaded && alt != file) loaded = mesh->Load(alt.c_str(), stamp);
    if (loaded)
        Log("navmesh: loaded %s (%d nodes, %d edges)", file.c_str(), mesh->NodeCount(), mesh->EdgeCount());
    else if (!mesh->Build(tris, blasts, &blastMesh))
    {
        Log("navmesh: no walkable floor found for %s", key.c_str());
        delete mesh;
        mesh = 0;
    }
    else
    {
        Log("navmesh: built %s in %u ms (%d nodes, %d edges)", key.c_str(), (unsigned)(GetTickCount() - t0), mesh->NodeCount(), mesh->EdgeCount());
        if (!mesh->Save(file.c_str(), stamp))
        {
            if (alt == file || !mesh->Save(alt.c_str(), stamp))
                Log("navmesh: could not write %s or %s", file.c_str(), alt.c_str());
            else
                Log("navmesh: wrote %s (the plugin folder is not writable)", alt.c_str());
        }
    }
    if (mesh)
    {
        // Flights only stop at what stops a body, shot-only meshes let runners through
        Sight body;
        std::vector<Tri> bodySolid(tris);
        bodySolid.insert(bodySolid.end(), blasts.begin(), blasts.end());
        body.Build(bodySolid);
        AddBoxes(*mesh, boxes, &body, wires);
    }

    std::vector<Vec3> bounds(pivots.size() * 2);
    for (size_t g = 0; g < pivots.size(); g++) { bounds[g * 2] = { 1e9f, 1e9f, 1e9f }; bounds[g * 2 + 1] = { -1e9f, -1e9f, -1e9f }; }
    for (size_t k = 0; k < blasts.size() && k < blastMesh.size(); k++)
    {
        size_t g = (size_t)blastMesh[k];
        if (g >= pivots.size()) continue;
        Vec3& lo = bounds[g * 2];
        Vec3& hi = bounds[g * 2 + 1];
        for (const Vec3& v : { blasts[k].a, blasts[k].b, blasts[k].c })
        {
            lo.x = min(lo.x, v.x); lo.y = min(lo.y, v.y); lo.z = min(lo.z, v.z);
            hi.x = max(hi.x, v.x); hi.y = max(hi.y, v.y); hi.z = max(hi.z, v.z);
        }
    }

    std::lock_guard<std::mutex> l(g_lock);
    if (generation != g_generation) { delete mesh; delete sight; return; }
    if (mesh)
    {
        delete g_ready; g_ready = mesh; g_readyPivots.swap(pivots);
        g_readyBounds.swap(bounds);
    }
    delete g_readySight;
    g_readySight = sight;
    for (int t = 1; t <= 2; t++) { g_net[t] = nets[t]; g_netSet[t] = netSet[t]; }
}

void MapNavInit(const char* pluginDir, void (*log)(const char* text))
{
    g_log = log;
    std::string base = std::string(pluginDir) + "BotMatch\\";
    CreateDirectoryA(base.c_str(), NULL);
    g_dir = base + "navmesh\\";
    CreateDirectoryA(g_dir.c_str(), NULL);
    // Defender may block writes under Documents; fall back to a cache in LOCALAPPDATA
    char local[MAX_PATH];
    if (GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH))
    {
        std::string alt = std::string(local) + "\\S4ModEX";
        CreateDirectoryA(alt.c_str(), NULL);
        alt += "\\BotMatch";
        CreateDirectoryA(alt.c_str(), NULL);
        alt += "\\navmesh";
        CreateDirectoryA(alt.c_str(), NULL);
        g_altDir = alt + "\\";
    }
}

void MapNavBegin()
{
    std::lock_guard<std::mutex> l(g_lock);
    g_generation++;
    g_scenes.clear();
    delete g_retired; g_retired = g_current; g_current = 0;
    delete g_ready; g_ready = 0;
    delete g_retiredSight; g_retiredSight = g_currentSight; g_currentSight = 0;
    delete g_readySight; g_readySight = 0;
    g_currentPivots.clear();
    g_readyPivots.clear();
    g_currentBounds.clear();
    g_readyBounds.clear();
    for (int t = 1; t <= 2; t++) g_netSet[t] = false;
}

void MapNavAddScene(const char* path)
{
    std::lock_guard<std::mutex> l(g_lock);
    for (const std::string& s : g_scenes) if (Lower(s.c_str()) == Lower(path)) return;
    g_scenes.push_back(path);
}

void MapNavEnd()
{
    std::vector<std::string> scenes;
    unsigned generation;
    {
        std::lock_guard<std::mutex> l(g_lock);
        generation = g_generation;
        for (const std::string& s : g_scenes) if (!IsIgnored(s)) scenes.push_back(s);
    }
    if (scenes.empty()) { Log("navmesh: no battle map scenes loaded"); return; }
    std::thread(Build, scenes, generation).detach();
}

const NavMesh* MapNavGet()
{
    std::lock_guard<std::mutex> l(g_lock);
    if (g_ready)
    {
        delete g_retired; g_retired = g_current;
        g_current = g_ready; g_ready = 0;
        g_currentPivots.swap(g_readyPivots);
        g_readyPivots.clear();
        g_currentBounds.swap(g_readyBounds);
        g_readyBounds.clear();
        g_broken.assign(g_currentPivots.size(), 0);
        g_blastCheck = 0;
        g_blastLogged = false;
    }
    if (g_readySight) { delete g_retiredSight; g_retiredSight = g_currentSight; g_currentSight = g_readySight; g_readySight = 0; }
    return g_current;
}

void MapNavUpdateBlasts(uint32_t now)
{
    // A part of a breakable object sits on its mesh's node or one of the node's parents
    const float NEAR_PART = 15.0f;
    if (!g_current || g_currentPivots.empty()) return;
    if (g_blastCheck && now - g_blastCheck < 250) return;
    g_blastCheck = now;

    std::vector<BlastPart> parts;
    if (!BlastPartsRead(parts)) return;

    std::vector<uint8_t> broken(g_currentPivots.size(), 0);
    std::vector<uint8_t> found(g_currentPivots.size(), 0);
    std::vector<uint8_t> taken(parts.size(), 0);
    int matched = 0;
    for (size_t g = 0; g < g_currentPivots.size(); g++)
    {
        // The closest level of the hierarchy with parts on it decides; the mesh is down when all those parts are
        for (const Vec3& p : g_currentPivots[g])
        {
            int hits = 0, down = 0;
            for (size_t k = 0; k < parts.size(); k++)
            {
                const BlastPart& part = parts[k];
                float dx = part.pos.x - p.x, dy = part.pos.y - p.y, dz = part.pos.z - p.z;
                if (dx * dx + dy * dy + dz * dz > NEAR_PART * NEAR_PART) continue;
                hits++;
                taken[k] = 1;
                if (part.broken) down++;
            }
            if (!hits) continue;
            matched++;
            found[g] = 1;
            broken[g] = down == hits;
            break;
        }
    }

    // Meshes placed as stored have their parts somewhere on the mesh itself: each leftover part goes to the
    // unmatched mesh it lies in whose middle is closest
    const float IN_MESH = 50.0f;
    std::vector<int> inside(g_currentPivots.size(), 0), down(g_currentPivots.size(), 0);
    std::vector<size_t> looseAt;
    if (g_currentBounds.size() == g_currentPivots.size() * 2)
        for (size_t k = 0; k < parts.size(); k++)
        {
            if (taken[k]) continue;
            const Vec3& q = parts[k].pos;
            int best = -1;
            float bestD = 0;
            for (size_t g = 0; g < g_currentPivots.size(); g++)
            {
                if (found[g]) continue;
                const Vec3& lo = g_currentBounds[g * 2];
                const Vec3& hi = g_currentBounds[g * 2 + 1];
                if (q.x < lo.x - IN_MESH || q.y < lo.y - IN_MESH || q.z < lo.z - IN_MESH ||
                    q.x > hi.x + IN_MESH || q.y > hi.y + IN_MESH || q.z > hi.z + IN_MESH) continue;
                float dx = q.x - (lo.x + hi.x) * 0.5f, dy = q.y - (lo.y + hi.y) * 0.5f, dz = q.z - (lo.z + hi.z) * 0.5f;
                float d = dx * dx + dy * dy + dz * dz;
                if (best < 0 || d < bestD) { best = (int)g; bestD = d; }
            }
            if (best < 0) { looseAt.push_back(k); continue; }
            inside[best]++;
            if (parts[k].broken) down[best]++;
        }
    for (size_t g = 0; g < g_currentPivots.size(); g++)
        if (!found[g] && inside[g])
        {
            matched++;
            broken[g] = down[g] == inside[g];
        }

    if (!g_blastLogged && !parts.empty())
    {
        g_blastLogged = true;
        Log("blasts: %u parts, %d of %u meshes matched", (unsigned)parts.size(), matched, (unsigned)g_currentPivots.size());
        for (size_t k = 0; k < looseAt.size() && k < 3; k++)
        {
            const Vec3& q = parts[looseAt[k]].pos;
            Log("blasts: part at %.0f %.0f %.0f is on no mesh", q.x, q.y, q.z);
        }
    }
    for (size_t g = 0; g < broken.size(); g++)
        if (g < g_broken.size() && broken[g] != g_broken[g])
        {
            Vec3 p = g_currentPivots[g].empty() ? Vec3{ 0, 0, 0 } : g_currentPivots[g][0];
            if (g_currentBounds.size() == g_currentPivots.size() * 2)
            {
                const Vec3& lo = g_currentBounds[g * 2];
                const Vec3& hi = g_currentBounds[g * 2 + 1];
                p = { (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f };
            }
            Log("blasts: mesh %u at %.0f %.0f %.0f %s", (unsigned)g, p.x, p.y, p.z, broken[g] ? "broken" : "back");
        }
    g_broken.swap(broken);
    g_current->SetBroken(g_broken);
}

const Sight* MapSightGet()
{
    std::lock_guard<std::mutex> l(g_lock);
    return g_currentSight;
}

bool MapNavNet(int team, Vec3& out)
{
    std::lock_guard<std::mutex> l(g_lock);
    if (team < 1 || team > 2 || !g_netSet[team]) return false;
    out = g_net[team];
    return true;
}
